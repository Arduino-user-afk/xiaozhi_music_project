#ifndef ESP32_MUSIC_H
#define ESP32_MUSIC_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "music.h"

class Http;

extern "C" {
#include "mp3dec.h"
}

extern "C" {
#include "m4a_decoder.h"
}

struct AudioChunk {
    uint8_t* data;
    size_t size;

    AudioChunk() : data(nullptr), size(0) {}
    AudioChunk(uint8_t* d, size_t s) : data(d), size(s) {}
};

enum AudioFormat {
    AUDIO_FORMAT_UNKNOWN = 0,
    AUDIO_FORMAT_MP3,
    AUDIO_FORMAT_M4A,
    AUDIO_FORMAT_WAV,
    AUDIO_FORMAT_FLAC,
    AUDIO_FORMAT_OGG
};

class Esp32Music : public Music {
public:
    enum DisplayMode {
        DISPLAY_MODE_SPECTRUM = 0,
        DISPLAY_MODE_LYRICS = 1
    };

    enum AudioSource {
        AUDIO_SOURCE_STREAM = 0,
        AUDIO_SOURCE_NETEASE = 1
    };

private:
    std::string last_downloaded_data_;
    std::string current_music_url_;
    std::string current_song_name_;
    bool song_name_displayed_;
    std::atomic<bool> is_radio_stream_;

    std::string current_lyric_url_;
    std::vector<std::pair<int, std::string>> lyrics_;
    std::mutex lyrics_mutex_;
    std::mutex stream_http_mutex_;
    Http* active_stream_http_;
    std::atomic<int> current_lyric_index_;
    std::thread lyric_thread_;
    std::atomic<bool> is_lyric_running_;

    std::atomic<DisplayMode> display_mode_;
    std::atomic<AudioSource> audio_source_;
    std::atomic<bool> is_playing_;
    std::atomic<bool> is_downloading_;
    std::thread play_thread_;
    std::thread download_thread_;
    int64_t current_play_time_ms_;
    int64_t last_frame_time_ms_;
    int total_frames_decoded_;

    std::queue<AudioChunk> audio_buffer_;
    std::mutex buffer_mutex_;
    std::condition_variable buffer_cv_;
    size_t buffer_size_;
    static constexpr size_t MAX_BUFFER_SIZE = 384 * 1024;
    static constexpr size_t MIN_BUFFER_SIZE = 64 * 1024;

    AudioFormat audio_format_;

    HMP3Decoder mp3_decoder_;
    MP3FrameInfo mp3_frame_info_;
    bool mp3_decoder_initialized_;

    HM4ADecoder m4a_decoder_;
    M4AFrameInfo m4a_frame_info_;
    bool m4a_decoder_initialized_;

    int original_sample_rate_;

    void DownloadAudioStream();
    void PlayAudioStream();
    void StartStreamingMusic(const std::string& song_name);
    void StopMusicStreaming();
    void ClearAudioBuffer();
    void SetActiveStreamHttp(Http* http);
    void ClearActiveStreamHttp(Http* http);
    void InterruptActiveStreamHttp();
    bool InitializeMp3Decoder();
    void CleanupMp3Decoder();
    bool InitializeM4ADecoder();
    void CleanupM4ADecoder();
    void ResetSampleRate();
    bool TryQqMusicLyric(const std::string& song_name, int n = 1);
    bool TryOpusStreamMusic(const std::string& song_name, const std::string& artist_name);
    bool DownloadLyrics(const std::string& lyric_url);
    bool ParseLyrics(const std::string& lyric_content);
    void LyricDisplayThread();
    void UpdateLyricDisplay(int64_t current_time_ms);
    size_t SkipId3Tag(uint8_t* data, size_t size);

    int16_t* final_pcm_data_fft = nullptr;

public:
    Esp32Music();
    ~Esp32Music();

    bool Download(const std::string& song_name, const std::string& artist_name) override;
    std::string GetDownloadResult() override;
    bool StartStreaming(const std::string& music_url) override;
    bool StopStreaming() override;
    size_t GetBufferSize() const override { return buffer_size_; }
    bool IsDownloading() const override { return is_downloading_.load() || is_playing_.load(); }
    int16_t* GetAudioData() override { return final_pcm_data_fft; }

    void SetDisplayMode(DisplayMode mode);
    DisplayMode GetDisplayMode() const { return display_mode_.load(); }

    void SetAudioSource(AudioSource source);
    AudioSource GetAudioSource() const { return audio_source_.load(); }

    void SetNowPlayingTitle(const std::string& title, bool is_radio = false) override;
};

#endif  // ESP32_MUSIC_H
