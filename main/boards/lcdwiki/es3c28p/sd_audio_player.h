#ifndef ES3C28P_SD_AUDIO_PLAYER_H
#define ES3C28P_SD_AUDIO_PLAYER_H

#include "audio_service.h"
#include "sd_card.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "esp_ae_rate_cvt.h"
#include "esp_audio_simple_dec.h"

enum class SdPlaybackMode : uint8_t {
    Single,      // stop after the current file
    Sequential,  // play all files in the folder in alphabetical order
    Random,      // play a random file from all audio files on the SD card
};

struct SdPlayerStatus {
    enum class State : uint8_t {
        Stopped,
        Playing,
        Paused,
        Error,
    };

    State state = State::Stopped;
    SdPlaybackMode mode = SdPlaybackMode::Single;
    std::string current_file;
    int current_index = -1;
    int track_count = 0;
    uint32_t position_ms = 0;
    uint32_t duration_ms = 0;
    std::string error;
};

// Background microSD audio player. Its own FreeRTOS task reads/decodes WAV
// (PCM16) and MP3 files into a PCM ring buffer and feeds AudioService through
// the LocalPcmSource interface; the audio output task is the only task that
// writes to the codec.
class SdAudioPlayer : public LocalPcmSource {
public:
    using StatusCallback = std::function<void(const SdPlayerStatus&)>;
    using TracksCallback = std::function<void(const std::vector<std::string>&)>;

    SdAudioPlayer(SdCard& sd_card, AudioService& audio_service);
    ~SdAudioPlayer() override;

    void Start();
    void SetStatusCallback(StatusCallback callback);
    void SetTracksCallback(TracksCallback callback);

    // Thread-safe, non-blocking command posting.
    void PostPlay(const std::string& path = "");
    void PostPause();
    void PostResume();
    void PostTogglePause();
    void PostStop();
    void PostNext();
    void PostRefresh();
    void PostSetMode(SdPlaybackMode mode);
    void PostCycleMode();
    void PostPlayAll(const std::string& folder = "");
    void PostPlayRandom(const std::string& folder = "");

    static const char* ModeName(SdPlaybackMode mode);
    static const char* ModeLabel(SdPlaybackMode mode);
    // Path relative to /sdcard (e.g. "Rock/song.mp3"), used by UI and MCP.
    static std::string RelativeName(const std::string& path);

    // Called from AudioService when server/notification audio takes over.
    void NotifyAudioInterrupted();
    // Called by the board remount task around SD card removal/insertion.
    void NotifyCardRemoved();
    void NotifyCardInserted();

    SdPlayerStatus GetStatus() const;
    std::vector<std::string> GetTracks() const;
    bool IsBusy() const;

    // LocalPcmSource: copies from the in-memory ring buffer only.
    int ReadPcm(int16_t* buffer, size_t samples) override;

    static std::string BaseName(const std::string& path);

private:
    enum class CommandType : uint8_t {
        Play,
        Pause,
        Resume,
        TogglePause,
        Stop,
        Next,
        Refresh,
        CardRemoved,
        PlayAll,
        PlayRandom,
        SetMode,
        CycleMode,
    };
    enum class PendingKind : uint8_t { None, Path, All, Random };
    struct Command {
        CommandType type = CommandType::Stop;
        char path[160] = {};
    };
    enum class Format : uint8_t { None, Wav, Mp3 };

    static constexpr size_t kRingCapacity = 24000;  // 1 s at 24 kHz mono
    static constexpr size_t kPrebufferSamples = 7200;
    static constexpr size_t kDecodeMinFreeSamples = 4096;
    static constexpr size_t kMaxTracks = 64;

    SdCard& sd_card_;
    AudioService& audio_service_;

    void* cmd_queue_ = nullptr;
    void* task_handle_ = nullptr;
    bool started_ = false;
    bool decoders_registered_ = false;

    mutable std::mutex status_mutex_;
    SdPlayerStatus status_;
    std::vector<std::string> tracks_;
    StatusCallback status_callback_;
    TracksCallback tracks_callback_;

    int16_t* ring_ = nullptr;
    mutable std::mutex ring_mutex_;
    size_t ring_head_ = 0;
    size_t ring_size_ = 0;
    std::atomic<bool> active_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> eof_{false};

    // Playback state owned by the player task.
    Format format_ = Format::None;
    FILE* file_ = nullptr;
    std::string current_path_;
    std::string last_selected_path_;
    PendingKind pending_kind_ = PendingKind::None;
    std::string pending_play_path_;
    SdPlaybackMode mode_ = SdPlaybackMode::Single;
    std::vector<std::string> playlist_;
    int output_rate_ = 24000;
    uint64_t file_size_ = 0;
    uint64_t bytes_consumed_ = 0;
    uint64_t decoded_source_frames_ = 0;
    int source_rate_ = 0;
    int source_channels_ = 0;
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    std::vector<int16_t> resample_buf_;
    std::vector<int16_t> mono_buf_;
    std::vector<uint8_t> in_buf_;
    std::vector<uint8_t> out_buf_;
    std::string last_error_;

    // WAV state
    int wav_channels_ = 0;
    int wav_rate_ = 0;
    uint32_t wav_data_remaining_ = 0;

    // MP3 state
    esp_audio_simple_dec_handle_t mp3_dec_ = nullptr;
    size_t in_len_ = 0;
    size_t in_pos_ = 0;
    bool input_eof_ = false;
    uint32_t mp3_bitrate_ = 0;
    bool mp3_info_valid_ = false;
    int mp3_rate_ = 0;
    int mp3_channels_ = 0;

    uint32_t duration_ms_ = 0;
    int64_t last_status_us_ = 0;

    static void TaskEntry(void* arg);
    void TaskMain();
    bool Enqueue(CommandType type, const std::string& path = "");
    void HandleCommand(const Command& command);
    void ScanTracks();
    void PublishStatus(bool force = false);
    void PublishTracks();
    bool StartTrack(const std::string& path);
    bool StartPlayAll(const std::string& folder);
    bool StartPlayRandom(const std::string& folder);
    bool BuildFolderPlaylist(const std::string& folder, std::vector<std::string>& out);
    void AdvanceAfterTrackEnd();
    void SetModeInternal(SdPlaybackMode mode);
    int PickRandomIndex(int exclude, size_t count) const;
    void ClearPending();
    void StopInternal(SdPlayerStatus::State final_state, const std::string& error);
    bool OpenWav();
    bool OpenMp3();
    void CloseStream();
    bool DecodeStep();
    bool FillRing(bool prebuffer);
    bool ConfigureResampler(int rate, int channels);
    bool PushDecoded(const uint8_t* pcm_bytes, size_t frames, int channels, int rate);
    bool PushMono(const int16_t* mono, size_t frames, int rate);
    void AppendRing(const int16_t* data, size_t count);
    size_t RingFree();
    size_t RingAvailable();
    bool RingIsEmpty();
    void ClearRing();
    bool ReadFileBytes(void* dst, size_t len, size_t* out_read);
    uint64_t CurrentFileSizeLocked();
};

#endif  // ES3C28P_SD_AUDIO_PLAYER_H
