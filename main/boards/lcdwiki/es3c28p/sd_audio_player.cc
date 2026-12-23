#include "sd_audio_player.h"

#include "application.h"
#include "config.h"

#include <esp_audio_dec_default.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#define TAG "SdAudioPlayer"

namespace {
constexpr const char* kMusicRoot = "/sdcard";
constexpr const char* kRateCvtTag = "SdAudioPlayer";

std::string ToLowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

uint16_t ReadU16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

uint32_t ReadU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
}  // namespace

SdAudioPlayer::SdAudioPlayer(SdCard& sd_card, AudioService& audio_service)
    : sd_card_(sd_card), audio_service_(audio_service), output_rate_(AUDIO_OUTPUT_SAMPLE_RATE) {}

SdAudioPlayer::~SdAudioPlayer() {
    CloseStream();
    if (ring_ != nullptr) {
        heap_caps_free(ring_);
        ring_ = nullptr;
    }
}

void SdAudioPlayer::Start() {
    if (started_) {
        return;
    }

    ring_ = static_cast<int16_t*>(
        heap_caps_malloc(kRingCapacity * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (ring_ == nullptr) {
        ring_ = static_cast<int16_t*>(
            heap_caps_malloc(kRingCapacity * sizeof(int16_t), MALLOC_CAP_8BIT));
    }
    if (ring_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate %u-byte PCM ring buffer",
                 static_cast<unsigned>(kRingCapacity * sizeof(int16_t)));
        return;
    }

    in_buf_.resize(4096);
    out_buf_.resize(8192);
    cmd_queue_ = xQueueCreate(8, sizeof(Command));
    if (cmd_queue_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create player command queue");
        return;
    }

    BaseType_t ok = xTaskCreate(TaskEntry, "sd_player", 8192, this, 2, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create SD player task");
        vQueueDelete(static_cast<QueueHandle_t>(cmd_queue_));
        cmd_queue_ = nullptr;
        return;
    }
    started_ = true;
}

void SdAudioPlayer::SetStatusCallback(StatusCallback callback) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    status_callback_ = std::move(callback);
}

void SdAudioPlayer::SetTracksCallback(TracksCallback callback) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    tracks_callback_ = std::move(callback);
}

bool SdAudioPlayer::Enqueue(CommandType type, const std::string& path) {
    if (cmd_queue_ == nullptr) {
        return false;
    }
    Command command;
    command.type = type;
    if (!path.empty()) {
        snprintf(command.path, sizeof(command.path), "%s", path.c_str());
    }
    return xQueueSend(static_cast<QueueHandle_t>(cmd_queue_), &command, 0) == pdTRUE;
}

void SdAudioPlayer::PostPlay(const std::string& path) { Enqueue(CommandType::Play, path); }
void SdAudioPlayer::PostPause() { Enqueue(CommandType::Pause); }
void SdAudioPlayer::PostResume() { Enqueue(CommandType::Resume); }
void SdAudioPlayer::PostTogglePause() { Enqueue(CommandType::TogglePause); }
void SdAudioPlayer::PostStop() { Enqueue(CommandType::Stop); }
void SdAudioPlayer::PostNext() { Enqueue(CommandType::Next); }
void SdAudioPlayer::PostRefresh() { Enqueue(CommandType::Refresh); }
void SdAudioPlayer::PostSetMode(SdPlaybackMode mode) {
    Enqueue(CommandType::SetMode, ModeName(mode));
}
void SdAudioPlayer::PostCycleMode() { Enqueue(CommandType::CycleMode); }
void SdAudioPlayer::PostPlayAll(const std::string& folder) {
    Enqueue(CommandType::PlayAll, folder);
}
void SdAudioPlayer::PostPlayRandom(const std::string& folder) {
    Enqueue(CommandType::PlayRandom, folder);
}

std::string SdAudioPlayer::RelativeName(const std::string& path) {
    std::string prefix = std::string(kMusicRoot) + "/";
    if (path.compare(0, prefix.size(), prefix) == 0) {
        return path.substr(prefix.size());
    }
    size_t start = 0;
    while (start < path.size() && path[start] == '/') {
        ++start;
    }
    return path.substr(start);
}

const char* SdAudioPlayer::ModeName(SdPlaybackMode mode) {
    switch (mode) {
        case SdPlaybackMode::Sequential:
            return "sequential";
        case SdPlaybackMode::Random:
            return "random";
        default:
            return "single";
    }
}

const char* SdAudioPlayer::ModeLabel(SdPlaybackMode mode) {
    switch (mode) {
        case SdPlaybackMode::Sequential:
            return "ALL";
        case SdPlaybackMode::Random:
            return "RND";
        default:
            return "1";
    }
}

void SdAudioPlayer::NotifyAudioInterrupted() { Enqueue(CommandType::Stop); }
void SdAudioPlayer::NotifyCardRemoved() { Enqueue(CommandType::CardRemoved); }
void SdAudioPlayer::NotifyCardInserted() { Enqueue(CommandType::Refresh); }

SdPlayerStatus SdAudioPlayer::GetStatus() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_;
}

std::vector<std::string> SdAudioPlayer::GetTracks() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return tracks_;
}

bool SdAudioPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return status_.state == SdPlayerStatus::State::Playing ||
           status_.state == SdPlayerStatus::State::Paused;
}

std::string SdAudioPlayer::BaseName(const std::string& path) {
    size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

void SdAudioPlayer::TaskEntry(void* arg) {
    auto* self = static_cast<SdAudioPlayer*>(arg);
    self->TaskMain();
    vTaskDelete(nullptr);
}

void SdAudioPlayer::TaskMain() {
    if (!decoders_registered_) {
        esp_audio_dec_register_default();
        esp_audio_simple_dec_register_default();
        decoders_registered_ = true;
    }

    ScanTracks();
    PublishStatus(true);

    while (true) {
        SdPlayerStatus::State state;
        {
            std::lock_guard<std::mutex> lock(status_mutex_);
            state = status_.state;
        }

        TickType_t wait = portMAX_DELAY;
        if (state == SdPlayerStatus::State::Playing && !paused_.load()) {
            wait = pdMS_TO_TICKS(10);
        } else if (state == SdPlayerStatus::State::Paused) {
            wait = pdMS_TO_TICKS(200);
        } else if (pending_kind_ != PendingKind::None) {
            wait = pdMS_TO_TICKS(200);
        }

        Command command;
        if (xQueueReceive(static_cast<QueueHandle_t>(cmd_queue_), &command, wait) == pdPASS) {
            HandleCommand(command);
            continue;
        }

        if ((state == SdPlayerStatus::State::Stopped || state == SdPlayerStatus::State::Error) &&
            pending_kind_ != PendingKind::None) {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                PendingKind kind = pending_kind_;
                std::string path = pending_play_path_;
                ClearPending();
                if (kind == PendingKind::All) {
                    StartPlayAll(path);
                } else if (kind == PendingKind::Random) {
                    StartPlayRandom(path);
                } else {
                    ESP_LOGI(TAG, "Starting queued playback: %s",
                             path.empty() ? "(last/first track)" : BaseName(path).c_str());
                    StartTrack(path);
                }
                continue;
            }
        }

        if (state == SdPlayerStatus::State::Playing && !paused_.load()) {
            if (!eof_.load() && RingFree() >= kDecodeMinFreeSamples) {
                if (!FillRing(false)) {
                    std::string error = last_error_.empty() ? "decode error" : last_error_;
                    StopInternal(SdPlayerStatus::State::Error, error);
                    continue;
                }
            }
            if (eof_.load() && RingIsEmpty()) {
                ESP_LOGI(TAG, "Track finished: %s", current_path_.c_str());
                AdvanceAfterTrackEnd();
                continue;
            }
            int64_t now = esp_timer_get_time();
            if (now - last_status_us_ >= 500000) {
                last_status_us_ = now;
                PublishStatus();
            }
        } else if (state == SdPlayerStatus::State::Paused) {
            int64_t now = esp_timer_get_time();
            if (now - last_status_us_ >= 500000) {
                last_status_us_ = now;
                PublishStatus();
            }
        }
    }
}

void SdAudioPlayer::ScanTracks() {
    auto files = sd_card_.ListAudioFiles(kMusicRoot, kMaxTracks);
    bool reset_playlist = false;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks_ = files;
        reset_playlist = playlist_.empty() || status_.state == SdPlayerStatus::State::Stopped ||
                         status_.state == SdPlayerStatus::State::Error;
        if (reset_playlist) {
            playlist_ = tracks_;
        }
        status_.track_count =
            static_cast<int>(playlist_.empty() ? tracks_.size() : playlist_.size());
    }
    ESP_LOGI(TAG, "Found %u audio files on SD card (recursive, up to depth %d)",
             static_cast<unsigned>(files.size()), 2);
    PublishTracks();
    PublishStatus(true);
}

void SdAudioPlayer::PublishTracks() {
    std::vector<std::string> tracks;
    TracksCallback callback;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks = tracks_;
        callback = tracks_callback_;
    }
    if (callback) {
        callback(tracks);
    }
}

void SdAudioPlayer::PublishStatus(bool force) {
    (void)force;
    SdPlayerStatus snapshot;
    StatusCallback callback;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.mode = mode_;
        status_.track_count =
            static_cast<int>(playlist_.empty() ? tracks_.size() : playlist_.size());
        if ((status_.state == SdPlayerStatus::State::Playing ||
             status_.state == SdPlayerStatus::State::Paused) &&
            source_rate_ > 0) {
            uint64_t buffered = RingAvailable();
            uint64_t buffered_source_frames = buffered * source_rate_ / output_rate_;
            uint64_t played = decoded_source_frames_ > buffered_source_frames
                                  ? decoded_source_frames_ - buffered_source_frames
                                  : 0;
            status_.position_ms =
                static_cast<uint32_t>(played * 1000ULL / static_cast<uint64_t>(source_rate_));
            status_.duration_ms = duration_ms_;
        }
        snapshot = status_;
        callback = status_callback_;
    }
    if (callback) {
        callback(snapshot);
    }
}

bool SdAudioPlayer::ReadFileBytes(void* dst, size_t len, size_t* out_read) {
    if (out_read != nullptr) {
        *out_read = 0;
    }
    std::lock_guard<std::recursive_mutex> lock(sd_card_.Mutex());
    if (file_ == nullptr || !sd_card_.IsMounted()) {
        return false;
    }
    size_t got = fread(dst, 1, len, file_);
    if (out_read != nullptr) {
        *out_read = got;
    }
    if (got < len && ferror(file_)) {
        return false;
    }
    return true;
}

bool SdAudioPlayer::OpenWav() {
    std::lock_guard<std::recursive_mutex> lock(sd_card_.Mutex());
    if (!sd_card_.IsMounted()) {
        last_error_ = "SD card not mounted";
        return false;
    }

    file_ = fopen(current_path_.c_str(), "rb");
    if (file_ == nullptr) {
        last_error_ = "cannot open file";
        return false;
    }

    file_size_ = CurrentFileSizeLocked();
    uint8_t header[12];
    if (fread(header, 1, sizeof(header), file_) != sizeof(header) ||
        memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) {
        last_error_ = "not a WAV file";
        return false;
    }

    bool have_fmt = false;
    bool have_data = false;
    uint32_t data_size = 0;
    while (!have_data) {
        uint8_t chunk[8];
        if (fread(chunk, 1, sizeof(chunk), file_) != sizeof(chunk)) {
            last_error_ = "truncated WAV header";
            return false;
        }
        uint32_t size = ReadU32(chunk + 4);
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (size < 16) {
                last_error_ = "invalid WAV fmt chunk";
                return false;
            }
            uint8_t fmt[16];
            if (fread(fmt, 1, sizeof(fmt), file_) != sizeof(fmt)) {
                last_error_ = "truncated WAV fmt chunk";
                return false;
            }
            uint16_t audio_format = ReadU16(fmt + 0);
            uint16_t channels = ReadU16(fmt + 2);
            uint32_t rate = ReadU32(fmt + 4);
            uint16_t bits = ReadU16(fmt + 14);
            if (audio_format != 1 || bits != 16 || (channels != 1 && channels != 2) ||
                rate < 8000 || rate > 48000) {
                last_error_ = "unsupported WAV format";
                return false;
            }
            wav_channels_ = channels;
            wav_rate_ = static_cast<int>(rate);
            have_fmt = true;
            if (size > 16) {
                fseek(file_, static_cast<long>(size - 16 + (size & 1)), SEEK_CUR);
            }
        } else if (memcmp(chunk, "data", 4) == 0) {
            if (!have_fmt) {
                last_error_ = "WAV data before fmt";
                return false;
            }
            if (size == 0 || size == 0xFFFFFFFF) {
                long pos = ftell(file_);
                if (pos < 0 || file_size_ <= static_cast<uint64_t>(pos)) {
                    last_error_ = "invalid WAV data chunk";
                    return false;
                }
                size = static_cast<uint32_t>(file_size_ - static_cast<uint64_t>(pos));
            }
            data_size = size;
            have_data = true;
        } else {
            fseek(file_, static_cast<long>(size + (size & 1)), SEEK_CUR);
        }
    }

    uint32_t bytes_per_second = static_cast<uint32_t>(wav_rate_ * wav_channels_ * 2);
    wav_data_remaining_ = data_size;
    duration_ms_ =
        bytes_per_second > 0
            ? static_cast<uint32_t>(static_cast<uint64_t>(data_size) * 1000ULL / bytes_per_second)
            : 0;
    format_ = Format::Wav;
    ESP_LOGI(TAG, "WAV opened: %s, %d Hz, %d ch, %u bytes, %u ms", BaseName(current_path_).c_str(),
             wav_rate_, wav_channels_, data_size, duration_ms_);
    return true;
}

bool SdAudioPlayer::OpenMp3() {
    {
        std::lock_guard<std::recursive_mutex> lock(sd_card_.Mutex());
        if (!sd_card_.IsMounted()) {
            last_error_ = "SD card not mounted";
            return false;
        }
        file_ = fopen(current_path_.c_str(), "rb");
        if (file_ == nullptr) {
            last_error_ = "cannot open file";
            return false;
        }
        file_size_ = CurrentFileSizeLocked();

        // Skip an ID3v2 tag so the frame parser starts at the first MP3 frame.
        uint8_t id3[10];
        if (fread(id3, 1, sizeof(id3), file_) == sizeof(id3) && memcmp(id3, "ID3", 3) == 0) {
            uint32_t tag_size = (static_cast<uint32_t>(id3[6] & 0x7F) << 21) |
                                (static_cast<uint32_t>(id3[7] & 0x7F) << 14) |
                                (static_cast<uint32_t>(id3[8] & 0x7F) << 7) |
                                static_cast<uint32_t>(id3[9] & 0x7F);
            if (static_cast<uint64_t>(tag_size) + 10 <= file_size_) {
                fseek(file_, static_cast<long>(tag_size + 10), SEEK_SET);
            } else {
                fseek(file_, 0, SEEK_SET);
            }
        } else {
            fseek(file_, 0, SEEK_SET);
        }
        bytes_consumed_ = static_cast<uint64_t>(ftell(file_));
    }

    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_err_t ret = esp_audio_simple_dec_open(&cfg, &mp3_dec_);
    if (ret != ESP_AUDIO_ERR_OK || mp3_dec_ == nullptr) {
        last_error_ = "MP3 decoder open failed";
        return false;
    }
    in_len_ = 0;
    in_pos_ = 0;
    input_eof_ = false;
    mp3_info_valid_ = false;
    mp3_bitrate_ = 0;
    duration_ms_ = 0;
    format_ = Format::Mp3;
    ESP_LOGI(TAG, "MP3 opened: %s, %u bytes", BaseName(current_path_).c_str(),
             static_cast<unsigned>(file_size_));
    return true;
}

bool SdAudioPlayer::DecodeStep() {
    if (format_ == Format::Wav) {
        if (wav_data_remaining_ == 0) {
            eof_.store(true);
            return true;
        }
        size_t frame_bytes = static_cast<size_t>(wav_channels_) * 2;
        size_t frames = std::min<size_t>(1024, wav_data_remaining_ / frame_bytes);
        if (frames == 0) {
            wav_data_remaining_ = 0;
            eof_.store(true);
            return true;
        }
        size_t want = frames * frame_bytes;
        size_t got = 0;
        if (!ReadFileBytes(in_buf_.data(), want, &got)) {
            last_error_ = "SD read failed";
            return false;
        }
        if (got < frame_bytes) {
            if (got == 0) {
                last_error_ = "SD read failed or truncated WAV";
                return false;
            }
            got = (got / frame_bytes) * frame_bytes;
        }
        size_t complete_frames = got / frame_bytes;
        wav_data_remaining_ -= static_cast<uint32_t>(complete_frames * frame_bytes);
        bytes_consumed_ += complete_frames * frame_bytes;
        if (!PushDecoded(in_buf_.data(), complete_frames, wav_channels_, wav_rate_)) {
            return false;
        }
        if (wav_data_remaining_ == 0) {
            eof_.store(true);
        }
        return true;
    }

    if (format_ == Format::Mp3) {
        if (in_pos_ >= in_len_) {
            if (input_eof_) {
                eof_.store(true);
                return true;
            }
            size_t got = 0;
            if (!ReadFileBytes(in_buf_.data(), in_buf_.size(), &got)) {
                last_error_ = "SD read failed";
                return false;
            }
            in_pos_ = 0;
            in_len_ = got;
            if (got == 0) {
                input_eof_ = true;
                eof_.store(true);
                return true;
            }
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in_buf_.data() + in_pos_;
        raw.len = static_cast<uint32_t>(in_len_ - in_pos_);
        raw.eos = false;
        esp_audio_simple_dec_out_t out = {};
        out.buffer = out_buf_.data();
        out.len = static_cast<uint32_t>(out_buf_.size());

        esp_audio_err_t ret = ESP_AUDIO_ERR_OK;
        for (int attempt = 0; attempt < 3; ++attempt) {
            raw.consumed = 0;
            out.decoded_size = 0;
            out.needed_size = 0;
            ret = esp_audio_simple_dec_process(mp3_dec_, &raw, &out);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out.needed_size > out_buf_.size()) {
                out_buf_.resize(out.needed_size + 1024);
                out.buffer = out_buf_.data();
                out.len = static_cast<uint32_t>(out_buf_.size());
                continue;
            }
            break;
        }
        if (ret != ESP_AUDIO_ERR_OK && ret != ESP_AUDIO_ERR_CONTINUE) {
            ESP_LOGW(TAG, "MP3 decode error: %d", static_cast<int>(ret));
            last_error_ = "MP3 decode error";
            return false;
        }
        if (raw.consumed == 0 && out.decoded_size == 0) {
            last_error_ = "MP3 parser made no progress";
            return false;
        }
        in_pos_ += raw.consumed;
        bytes_consumed_ += raw.consumed;
        if (in_pos_ >= in_len_ && input_eof_) {
            eof_.store(true);
        }

        if (out.decoded_size > 0) {
            if (!mp3_info_valid_) {
                esp_audio_simple_dec_info_t info = {};
                if (esp_audio_simple_dec_get_info(mp3_dec_, &info) != ESP_AUDIO_ERR_OK) {
                    last_error_ = "MP3 info unavailable";
                    return false;
                }
                if (info.bits_per_sample != 16 || (info.channel != 1 && info.channel != 2) ||
                    info.sample_rate < 8000 || info.sample_rate > 48000) {
                    last_error_ = "unsupported MP3 format";
                    return false;
                }
                mp3_rate_ = static_cast<int>(info.sample_rate);
                mp3_channels_ = info.channel;
                mp3_bitrate_ = info.bitrate;
                mp3_info_valid_ = true;
                if (mp3_bitrate_ > 0 && file_size_ > 0) {
                    uint32_t bitrate_bps = mp3_bitrate_;
                    // The MP3 parser reports kbps in current component builds;
                    // accept bits/s as well for older/newer versions.
                    if (bitrate_bps < 1000) {
                        bitrate_bps *= 1000;
                    }
                    duration_ms_ = static_cast<uint32_t>((file_size_ * 8ULL * 1000ULL) /
                                                         static_cast<uint64_t>(bitrate_bps));
                }
            }
            size_t frame_bytes = static_cast<size_t>(mp3_channels_) * 2;
            size_t frames = out.decoded_size / frame_bytes;
            if (frames > 0 && !PushDecoded(out.buffer, frames, mp3_channels_, mp3_rate_)) {
                return false;
            }
        }
        return true;
    }

    return false;
}

bool SdAudioPlayer::ConfigureResampler(int rate, int channels) {
    if (rate < 8000 || rate > 48000 || (channels != 1 && channels != 2)) {
        last_error_ = "unsupported PCM format";
        return false;
    }
    if (resampler_ != nullptr && source_rate_ == rate) {
        source_channels_ = channels;
        return true;
    }
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
    }
    source_rate_ = rate;
    source_channels_ = channels;
    if (rate != output_rate_) {
        esp_ae_rate_cvt_cfg_t cfg = {};
        cfg.src_rate = static_cast<uint32_t>(rate);
        cfg.dest_rate = static_cast<uint32_t>(output_rate_);
        cfg.channel = ESP_AUDIO_MONO;
        cfg.bits_per_sample = ESP_AUDIO_BIT16;
        cfg.complexity = 2;
        cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
        esp_ae_rate_cvt_handle_t handle = nullptr;
        esp_ae_err_t ret = esp_ae_rate_cvt_open(&cfg, &handle);
        if (ret != 0 || handle == nullptr) {
            ESP_LOGE(TAG, "Failed to create resampler %d -> %d: %d", rate, output_rate_,
                     static_cast<int>(ret));
            last_error_ = "resampler init failed";
            return false;
        }
        resampler_ = handle;
        ESP_LOGI(kRateCvtTag, "Resampling %d Hz -> %d Hz", rate, output_rate_);
    }
    return true;
}

bool SdAudioPlayer::PushMono(const int16_t* mono, size_t frames, int rate) {
    (void)rate;
    if (resampler_ == nullptr) {
        AppendRing(mono, frames);
        decoded_source_frames_ += frames;
        return true;
    }
    uint32_t max_out = 0;
    esp_ae_rate_cvt_get_max_out_sample_num(resampler_, static_cast<uint32_t>(frames), &max_out);
    if (max_out == 0) {
        max_out = static_cast<uint32_t>(frames * output_rate_ / source_rate_ + 16);
    }
    resample_buf_.resize(max_out);
    uint32_t actual_out = max_out;
    esp_ae_rate_cvt_process(resampler_,
                            reinterpret_cast<esp_ae_sample_t>(const_cast<int16_t*>(mono)),
                            static_cast<uint32_t>(frames),
                            reinterpret_cast<esp_ae_sample_t>(resample_buf_.data()), &actual_out);
    AppendRing(resample_buf_.data(), actual_out);
    decoded_source_frames_ += frames;
    return true;
}

bool SdAudioPlayer::PushDecoded(const uint8_t* pcm_bytes, size_t frames, int channels, int rate) {
    if (frames == 0) {
        return true;
    }
    if (!ConfigureResampler(rate, channels)) {
        return false;
    }
    const int16_t* samples = reinterpret_cast<const int16_t*>(pcm_bytes);
    if (channels == 2) {
        mono_buf_.resize(frames);
        for (size_t i = 0; i < frames; ++i) {
            int32_t left = samples[i * 2];
            int32_t right = samples[i * 2 + 1];
            mono_buf_[i] = static_cast<int16_t>((left + right) / 2);
        }
        return PushMono(mono_buf_.data(), frames, rate);
    }
    return PushMono(samples, frames, rate);
}

void SdAudioPlayer::AppendRing(const int16_t* data, size_t count) {
    if (count == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(ring_mutex_);
    size_t free_space = kRingCapacity - ring_size_;
    if (count > free_space) {
        ESP_LOGW(TAG, "PCM ring overflow, dropping %u samples",
                 static_cast<unsigned>(count - free_space));
        count = free_space;
    }
    size_t write_pos = (ring_head_ + ring_size_) % kRingCapacity;
    size_t first = std::min(count, kRingCapacity - write_pos);
    memcpy(ring_ + write_pos, data, first * sizeof(int16_t));
    if (count > first) {
        memcpy(ring_, data + first, (count - first) * sizeof(int16_t));
    }
    ring_size_ += count;
}

size_t SdAudioPlayer::RingFree() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    return kRingCapacity - ring_size_;
}

size_t SdAudioPlayer::RingAvailable() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    return ring_size_;
}

bool SdAudioPlayer::RingIsEmpty() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    return ring_size_ == 0;
}

void SdAudioPlayer::ClearRing() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    ring_head_ = 0;
    ring_size_ = 0;
}

int SdAudioPlayer::ReadPcm(int16_t* buffer, size_t samples) {
    if (!active_.load() || paused_.load()) {
        return 0;
    }
    size_t copied = 0;
    bool empty = false;
    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        copied = std::min(samples, ring_size_);
        if (copied > 0) {
            size_t first = std::min(copied, kRingCapacity - ring_head_);
            memcpy(buffer, ring_ + ring_head_, first * sizeof(int16_t));
            if (copied > first) {
                memcpy(buffer + first, ring_, (copied - first) * sizeof(int16_t));
            }
            ring_head_ = (ring_head_ + copied) % kRingCapacity;
            ring_size_ -= copied;
        }
        empty = ring_size_ == 0;
    }
    if (copied == 0 && empty && eof_.load()) {
        return -1;
    }
    return static_cast<int>(copied);
}

uint64_t SdAudioPlayer::CurrentFileSizeLocked() {
    if (file_ == nullptr) {
        return 0;
    }
    long current = ftell(file_);
    fseek(file_, 0, SEEK_END);
    long end = ftell(file_);
    fseek(file_, current, SEEK_SET);
    return end > 0 ? static_cast<uint64_t>(end) : 0;
}

bool SdAudioPlayer::FillRing(bool prebuffer) {
    while (!eof_.load() && RingFree() >= kDecodeMinFreeSamples) {
        if (!DecodeStep()) {
            return false;
        }
        if (prebuffer && RingAvailable() >= kPrebufferSamples) {
            break;
        }
    }
    return true;
}

void SdAudioPlayer::CloseStream() {
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
    }
    if (mp3_dec_ != nullptr) {
        esp_audio_simple_dec_close(mp3_dec_);
        mp3_dec_ = nullptr;
    }
    if (file_ != nullptr) {
        std::lock_guard<std::recursive_mutex> lock(sd_card_.Mutex());
        fclose(file_);
        file_ = nullptr;
    }
    format_ = Format::None;
    input_eof_ = false;
    in_len_ = 0;
    in_pos_ = 0;
    wav_channels_ = 0;
    wav_rate_ = 0;
    wav_data_remaining_ = 0;
    mp3_info_valid_ = false;
    mp3_bitrate_ = 0;
    mp3_rate_ = 0;
    mp3_channels_ = 0;
    source_rate_ = 0;
    source_channels_ = 0;
}

bool SdAudioPlayer::StartTrack(const std::string& requested_path) {
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGW(TAG, "Playback request ignored: device is not idle");
        return false;
    }

    std::string resolved = requested_path;
    std::vector<std::string> tracks;
    std::vector<std::string> playlist;
    std::string current_file;
    int current_index = -1;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks = tracks_;
        playlist = playlist_;
        current_file = status_.current_file;
        current_index = status_.current_index;
    }
    if (tracks.empty()) {
        ScanTracks();
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks = tracks_;
        playlist = playlist_;
    }
    if (playlist.empty()) {
        playlist = tracks;
    }
    auto find_in = [](const std::vector<std::string>& list, const std::string& value) {
        auto it = std::find(list.begin(), list.end(), value);
        return it == list.end() ? -1 : static_cast<int>(it - list.begin());
    };
    if (resolved.empty()) {
        if (playlist.empty()) {
            last_error_ = "no audio files";
            StopInternal(SdPlayerStatus::State::Error, last_error_);
            return false;
        }
        if (mode_ == SdPlaybackMode::Random) {
            int exclude = find_in(playlist, current_file);
            if (exclude < 0) {
                exclude = current_index;
            }
            int index = PickRandomIndex(exclude, playlist.size());
            resolved = playlist[index >= 0 ? index : 0];
        } else if (!last_selected_path_.empty() && find_in(playlist, last_selected_path_) >= 0) {
            resolved = last_selected_path_;
        } else {
            resolved = playlist[0];
        }
    } else {
        std::string root_prefix = std::string(kMusicRoot) + "/";
        if (resolved.compare(0, root_prefix.size(), root_prefix) != 0 && resolved.front() != '/') {
            std::string wanted = ToLowerCopy(RelativeName(resolved));
            std::string match;
            for (const auto& track : tracks) {
                if (ToLowerCopy(RelativeName(track)) == wanted) {
                    match = track;
                    break;
                }
            }
            if (match.empty()) {
                for (const auto& track : tracks) {
                    if (ToLowerCopy(BaseName(track)) == wanted) {
                        match = track;
                        break;
                    }
                }
            }
            resolved = !match.empty() ? match : root_prefix + RelativeName(resolved);
        } else if (resolved.compare(0, root_prefix.size(), root_prefix) != 0) {
            resolved = root_prefix + RelativeName(resolved);
        }
        if (find_in(playlist, resolved) < 0) {
            playlist = tracks;
        }
    }

    // Stop any current stream before opening the new one.
    active_.store(false);
    paused_.store(false);
    eof_.store(false);
    audio_service_.StopLocalPcmSource();
    CloseStream();
    ClearRing();

    last_error_.clear();
    current_path_ = resolved;
    file_size_ = 0;
    bytes_consumed_ = 0;
    decoded_source_frames_ = 0;
    duration_ms_ = 0;

    std::string lower = ToLowerCopy(resolved);
    bool is_wav = lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".wav") == 0;
    bool is_mp3 = lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".mp3") == 0;
    bool opened = false;
    if (is_wav) {
        opened = OpenWav();
    } else if (is_mp3) {
        opened = OpenMp3();
    } else {
        last_error_ = "unsupported file type";
    }
    if (!opened) {
        if (file_ != nullptr) {
            std::lock_guard<std::recursive_mutex> lock(sd_card_.Mutex());
            fclose(file_);
            file_ = nullptr;
        }
        CloseStream();
        StopInternal(SdPlayerStatus::State::Error,
                     last_error_.empty() ? "cannot open audio" : last_error_);
        return false;
    }

    if (!FillRing(true)) {
        std::string error = last_error_.empty() ? "decode error" : last_error_;
        StopInternal(SdPlayerStatus::State::Error, error);
        return false;
    }
    if (eof_.load() && RingIsEmpty()) {
        StopInternal(SdPlayerStatus::State::Error, "empty audio file");
        return false;
    }

    int index = find_in(playlist, resolved);
    if (index < 0) {
        playlist = tracks;
        index = find_in(playlist, resolved);
    }
    playlist_ = playlist;
    last_selected_path_ = resolved;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.state = SdPlayerStatus::State::Playing;
        status_.mode = mode_;
        status_.current_file = resolved;
        status_.current_index = index;
        status_.track_count = static_cast<int>(playlist_.size());
        status_.position_ms = 0;
        status_.duration_ms = duration_ms_;
        status_.error.clear();
    }
    active_.store(true);
    paused_.store(false);
    last_status_us_ = esp_timer_get_time();
    PublishStatus(true);
    audio_service_.StartLocalPcmSource(this);
    ESP_LOGI(TAG, "Playing %s (index %d/%u)", RelativeName(resolved).c_str(), index,
             static_cast<unsigned>(playlist_.size()));
    return true;
}

int SdAudioPlayer::PickRandomIndex(int exclude, size_t count) const {
    if (count == 0) {
        return -1;
    }
    if (count == 1) {
        return 0;
    }
    bool has_exclude = exclude >= 0 && static_cast<size_t>(exclude) < count;
    uint32_t span = static_cast<uint32_t>(has_exclude ? count - 1 : count);
    int index = static_cast<int>(esp_random() % span);
    if (has_exclude && index >= exclude) {
        ++index;
    }
    return index;
}

void SdAudioPlayer::ClearPending() {
    pending_kind_ = PendingKind::None;
    pending_play_path_.clear();
}

void SdAudioPlayer::SetModeInternal(SdPlaybackMode mode) {
    mode_ = mode;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.mode = mode_;
    }
    ESP_LOGI(TAG, "Playback mode: %s", ModeName(mode_));
    PublishStatus(true);
}

bool SdAudioPlayer::BuildFolderPlaylist(const std::string& folder, std::vector<std::string>& out) {
    out.clear();
    std::string normalized = folder;
    std::string root_prefix = std::string(kMusicRoot) + "/";
    if (normalized.compare(0, root_prefix.size(), root_prefix) == 0) {
        normalized = normalized.substr(root_prefix.size());
    }
    while (!normalized.empty() && normalized.front() == '/') {
        normalized.erase(normalized.begin());
    }
    while (!normalized.empty() && normalized.back() == '/') {
        normalized.pop_back();
    }

    std::vector<std::string> tracks;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks = tracks_;
    }
    if (tracks.empty()) {
        ScanTracks();
        std::lock_guard<std::mutex> lock(status_mutex_);
        tracks = tracks_;
    }
    if (tracks.empty()) {
        return false;
    }
    if (normalized.empty()) {
        out = tracks;
        return true;
    }

    std::string prefix = ToLowerCopy(normalized) + "/";
    for (const auto& track : tracks) {
        if (ToLowerCopy(RelativeName(track)).compare(0, prefix.size(), prefix) == 0) {
            out.push_back(track);
        }
    }
    return !out.empty();
}

bool SdAudioPlayer::StartPlayAll(const std::string& folder) {
    std::vector<std::string> playlist;
    if (!BuildFolderPlaylist(folder, playlist)) {
        last_error_ = "no audio files in folder";
        StopInternal(SdPlayerStatus::State::Error, last_error_);
        return false;
    }
    playlist_ = playlist;
    return StartTrack(playlist_[0]);
}

bool SdAudioPlayer::StartPlayRandom(const std::string& folder) {
    std::vector<std::string> playlist;
    if (!BuildFolderPlaylist(folder, playlist)) {
        last_error_ = "no audio files in folder";
        StopInternal(SdPlayerStatus::State::Error, last_error_);
        return false;
    }
    playlist_ = playlist;

    std::string current_file;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_file = status_.current_file;
    }
    int current = -1;
    for (size_t i = 0; i < playlist.size(); ++i) {
        if (playlist[i] == current_file) {
            current = static_cast<int>(i);
            break;
        }
    }
    int index = PickRandomIndex(current, playlist.size());
    if (index < 0) {
        index = 0;
    }
    ESP_LOGI(TAG, "Random pick: %s", RelativeName(playlist[index]).c_str());
    return StartTrack(playlist[index]);
}

void SdAudioPlayer::AdvanceAfterTrackEnd() {
    std::vector<std::string> playlist = playlist_;
    if (playlist.empty()) {
        std::lock_guard<std::mutex> lock(status_mutex_);
        playlist = tracks_;
    }
    std::string current_file;
    SdPlaybackMode mode = SdPlaybackMode::Single;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_file = status_.current_file;
        mode = mode_;
    }
    int current = -1;
    for (size_t i = 0; i < playlist.size(); ++i) {
        if (playlist[i] == current_file) {
            current = static_cast<int>(i);
            break;
        }
    }
    if (mode == SdPlaybackMode::Sequential) {
        int next = current >= 0 ? current + 1 : 0;
        if (next < static_cast<int>(playlist.size())) {
            ESP_LOGI(TAG, "Auto-advance (sequential): %s", RelativeName(playlist[next]).c_str());
            StartTrack(playlist[next]);
            return;
        }
        ESP_LOGI(TAG, "Playlist finished in sequential mode");
    } else if (mode == SdPlaybackMode::Random && !playlist.empty()) {
        int next = PickRandomIndex(current, playlist.size());
        if (next >= 0) {
            ESP_LOGI(TAG, "Auto-advance (random): %s", RelativeName(playlist[next]).c_str());
            StartTrack(playlist[next]);
            return;
        }
    }
    StopInternal(SdPlayerStatus::State::Stopped, "");
}

void SdAudioPlayer::StopInternal(SdPlayerStatus::State final_state, const std::string& error) {
    active_.store(false);
    paused_.store(false);
    eof_.store(false);
    audio_service_.StopLocalPcmSource();

    std::string previous_path = current_path_;
    uint32_t previous_duration = duration_ms_;
    CloseStream();
    ClearRing();

    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status_.state = final_state;
        if (final_state == SdPlayerStatus::State::Error) {
            status_.current_file = previous_path;
            status_.duration_ms = previous_duration;
            status_.position_ms = 0;
            status_.error = error;
        } else {
            status_.current_file.clear();
            status_.current_index = -1;
            status_.duration_ms = 0;
            status_.position_ms = 0;
            status_.error.clear();
        }
        status_.track_count =
            static_cast<int>(playlist_.empty() ? tracks_.size() : playlist_.size());
    }
    current_path_.clear();

    if (final_state == SdPlayerStatus::State::Error) {
        ESP_LOGE(TAG, "Playback error: %s", error.c_str());
    }
    PublishStatus(true);
}

void SdAudioPlayer::HandleCommand(const Command& command) {
    switch (command.type) {
        case CommandType::Play: {
            std::string path = command.path;
            if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                // Voice/MCP playback requests arrive while the assistant is
                // still speaking/listening. Remember the request and start it
                // as soon as the dialog returns to idle.
                ClearPending();
                pending_kind_ = PendingKind::Path;
                pending_play_path_ = path;
                ESP_LOGI(TAG, "Play queued until idle: %s",
                         path.empty() ? "(last/first track)" : BaseName(path).c_str());
                break;
            }
            ClearPending();
            StartTrack(path);
            break;
        }
        case CommandType::PlayAll: {
            SetModeInternal(SdPlaybackMode::Sequential);
            if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                ClearPending();
                pending_kind_ = PendingKind::All;
                pending_play_path_ = command.path;
                ESP_LOGI(TAG, "Play-all queued until idle (folder=%s)",
                         command.path[0] ? command.path : "(all)");
                break;
            }
            ClearPending();
            StartPlayAll(command.path);
            break;
        }
        case CommandType::PlayRandom: {
            SetModeInternal(SdPlaybackMode::Random);
            if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                ClearPending();
                pending_kind_ = PendingKind::Random;
                pending_play_path_ = command.path;
                ESP_LOGI(TAG, "Play-random queued until idle (folder=%s)",
                         command.path[0] ? command.path : "(all)");
                break;
            }
            ClearPending();
            StartPlayRandom(command.path);
            break;
        }
        case CommandType::SetMode: {
            std::string name = ToLowerCopy(command.path);
            if (name == "single") {
                SetModeInternal(SdPlaybackMode::Single);
            } else if (name == "sequential" || name == "all") {
                SetModeInternal(SdPlaybackMode::Sequential);
            } else if (name == "random" || name == "shuffle") {
                SetModeInternal(SdPlaybackMode::Random);
            } else {
                ESP_LOGW(TAG, "Unknown playback mode: %s", command.path);
            }
            break;
        }
        case CommandType::CycleMode: {
            SdPlaybackMode next = SdPlaybackMode::Single;
            if (mode_ == SdPlaybackMode::Single) {
                next = SdPlaybackMode::Sequential;
            } else if (mode_ == SdPlaybackMode::Sequential) {
                next = SdPlaybackMode::Random;
            }
            SetModeInternal(next);
            break;
        }
        case CommandType::Pause: {
            SdPlayerStatus::State state;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                state = status_.state;
            }
            if (state == SdPlayerStatus::State::Playing) {
                paused_.store(true);
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    status_.state = SdPlayerStatus::State::Paused;
                }
                ESP_LOGI(TAG, "Paused %s", BaseName(current_path_).c_str());
                PublishStatus(true);
            }
            break;
        }
        case CommandType::Resume: {
            SdPlayerStatus::State state;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                state = status_.state;
            }
            if (state == SdPlayerStatus::State::Paused) {
                paused_.store(false);
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    status_.state = SdPlayerStatus::State::Playing;
                }
                ESP_LOGI(TAG, "Resumed %s", BaseName(current_path_).c_str());
                PublishStatus(true);
            }
            break;
        }
        case CommandType::TogglePause: {
            SdPlayerStatus::State state;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                state = status_.state;
            }
            if (state == SdPlayerStatus::State::Playing) {
                paused_.store(true);
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    status_.state = SdPlayerStatus::State::Paused;
                }
                ESP_LOGI(TAG, "Paused %s", BaseName(current_path_).c_str());
                PublishStatus(true);
            } else if (state == SdPlayerStatus::State::Paused) {
                paused_.store(false);
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    status_.state = SdPlayerStatus::State::Playing;
                }
                ESP_LOGI(TAG, "Resumed %s", BaseName(current_path_).c_str());
                PublishStatus(true);
            } else {
                StartTrack("");
            }
            break;
        }
        case CommandType::Stop: {
            ClearPending();
            SdPlayerStatus::State state;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                state = status_.state;
            }
            if (state != SdPlayerStatus::State::Stopped) {
                ESP_LOGI(TAG, "Stopped %s", BaseName(current_path_).c_str());
            }
            // Always run the cleanup path: it is idempotent and guarantees
            // that a pending/lingering local stream is released even if a
            // previous state update was missed.
            StopInternal(SdPlayerStatus::State::Stopped, "");
            break;
        }
        case CommandType::Next: {
            std::vector<std::string> playlist = playlist_;
            std::string current_file;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                if (playlist.empty()) {
                    playlist = tracks_;
                }
                current_file = status_.current_file;
            }
            if (playlist.empty()) {
                ScanTracks();
                std::lock_guard<std::mutex> lock(status_mutex_);
                playlist = tracks_;
            }
            if (!playlist.empty()) {
                int current = -1;
                for (size_t i = 0; i < playlist.size(); ++i) {
                    if (playlist[i] == current_file) {
                        current = static_cast<int>(i);
                        break;
                    }
                }
                int next = 0;
                if (mode_ == SdPlaybackMode::Random) {
                    next = PickRandomIndex(current, playlist.size());
                    if (next < 0) {
                        next = 0;
                    }
                } else if (current >= 0) {
                    next = (current + 1) % static_cast<int>(playlist.size());
                }
                ClearPending();
                StartTrack(playlist[next]);
            }
            break;
        }
        case CommandType::Refresh: {
            ScanTracks();
            break;
        }
        case CommandType::CardRemoved: {
            ClearPending();
            SdPlayerStatus::State state;
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                state = status_.state;
            }
            if (state == SdPlayerStatus::State::Playing || state == SdPlayerStatus::State::Paused) {
                StopInternal(SdPlayerStatus::State::Error, "SD card removed");
            } else {
                ScanTracks();
            }
            break;
        }
    }
}
