#include <cstring>
#include <algorithm>
#include <chrono>
#include <map>
#include <sstream>
#include <memory>
#include <cJSON.h>
#include <esp_pthread.h>

#include "esp32_music.h"
#include "board.h"
#include "application.h"
#include "display.h"
#include "audio_codec.h"

static const char* TAG = "Esp32Music";

// URL编码函数
std::string url_encode(const std::string& str) {
    std::string encoded;
    char hex[4];
    
    for (size_t i = 0; i < str.length(); i++) {
        unsigned char c = str[i];
        
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else if (c == ' ') {
            encoded += '+';  // 空格编码为'+'或'%20'
        } else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            encoded += hex;
        }
    }
    return encoded;
}

// URL path segment encoding (space => %20, not '+')
std::string url_encode_path_segment(const std::string& str) {
    std::string encoded;
    char hex[4];

    for (size_t i = 0; i < str.length(); i++) {
        unsigned char c = str[i];

        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            encoded += hex;
        }
    }
    return encoded;
}

// URL处理函数
std::string process_url_with_params(const std::string& base_url, const std::map<std::string, std::string>& params) {
    std::string result_url = base_url + "?";
    for (const auto& param : params) {
        result_url += param.first + "=" + url_encode(param.second) + "&";
    }
    // 移除最后一个多余的"&"
    if (!params.empty()) {
        result_url.pop_back();
    }
    return result_url;
}

Esp32Music::Esp32Music() : last_downloaded_data_(), current_music_url_(), current_song_name_(),
                         song_name_displayed_(false), is_radio_stream_(false), current_lyric_url_(), lyrics_(),
                         lyrics_mutex_(), stream_http_mutex_(), active_stream_http_(nullptr),
                         current_lyric_index_(-1), lyric_thread_(), is_lyric_running_(false),
                         display_mode_(DISPLAY_MODE_LYRICS), audio_source_(AUDIO_SOURCE_STREAM),
                         is_playing_(false), is_downloading_(false), play_thread_(), download_thread_(),
                         current_play_time_ms_(0), last_frame_time_ms_(0), total_frames_decoded_(0),
                         audio_buffer_(), buffer_mutex_(), buffer_cv_(), buffer_size_(0),
                         audio_format_(AUDIO_FORMAT_UNKNOWN), mp3_decoder_(nullptr), mp3_frame_info_(),
                         mp3_decoder_initialized_(false), m4a_decoder_(nullptr), m4a_frame_info_(),
                         m4a_decoder_initialized_(false), original_sample_rate_(24000),
                         final_pcm_data_fft(nullptr) {
    ESP_LOGI(TAG, "Music player initialized with lyrics display mode");
    InitializeMp3Decoder();
    InitializeM4ADecoder();
}

Esp32Music::~Esp32Music() {
    ESP_LOGI(TAG, "Destroying music player - stopping all operations");
    
    // 停止播放和下载
    is_playing_ = false;
    is_downloading_ = false;
    InterruptActiveStreamHttp();
    
    // 通知所有等待的线程
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
    
    // 等待下载线程结束
    if (download_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for download thread to finish");
        download_thread_.join();
        ESP_LOGI(TAG, "Download thread finished");
    }
    
    // 等待播放线程结束（最多等待5秒）
    if (play_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for playback thread to finish (max 5 seconds)");
        std::atomic<bool> thread_finished(false);
        std::thread watchdog([&thread_finished]() {
            vTaskDelay(pdMS_TO_TICKS(5000));
            if (!thread_finished.load()) {
                ESP_LOGW(TAG, "Playback thread did not finish in time, forcing termination");
            }
        });
        
        // 再次设置停止标志
        is_playing_ = false;
        
        // 通知条件变量
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();
        }
        
        // 检查线程是否已经结束
        if (!play_thread_.joinable()) {
            thread_finished = true;
        }
        
        if (play_thread_.joinable()) {
            play_thread_.join();
        }
        if (watchdog.joinable()) {
            watchdog.join();
        }
        ESP_LOGI(TAG, "Playback thread finished");
    }
    
    // 等待歌词线程结束
    if (lyric_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for lyric thread to finish");
        lyric_thread_.join();
        ESP_LOGI(TAG, "Lyric thread finished");
    }
    
    // 清理缓冲区和解码器
    ClearAudioBuffer();
    CleanupMp3Decoder();
    CleanupM4ADecoder();
    
    ESP_LOGI(TAG, "Music player destroyed successfully");
}

bool Esp32Music::Download(const std::string& song_name, const std::string& artist_name) {
    ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986/1074768087");
    ESP_LOGI(TAG, "该源码固件使用作者付费秘钥与服务器,纯为爱发电，感谢大家支持!");
    ESP_LOGI(TAG, "Starting to get music details for: %s", song_name.c_str());
    
    // ★★★ 关键修复：在播放新歌曲前，立即停止旧的歌词线程并清空歌词数据 ★★★
    if (is_lyric_running_) {
        ESP_LOGI(TAG, "Stopping previous lyric thread before new song");
        is_lyric_running_ = false;
        if (lyric_thread_.joinable()) {
            lyric_thread_.join();
        }
    }
    
    // 清空旧歌词数据
    {
        std::lock_guard<std::mutex> lock(lyrics_mutex_);
        lyrics_.clear();
        current_lyric_index_ = -1;
    }
    
    // 清空旧歌词URL
    current_lyric_url_.clear();
    
    // 清空之前的下载数据
    last_downloaded_data_.clear();
    
    // 保存歌名用于后续显示
    SetNowPlayingTitle(song_name, false);

    AudioSource selected_source = audio_source_.load();
    ESP_LOGI(TAG, "Current audio source: %s",
             selected_source == AUDIO_SOURCE_STREAM ? "STREAM_OPUS" : "NETEASE_MP3");
    if (selected_source == AUDIO_SOURCE_STREAM) {
        if (TryOpusStreamMusic(song_name, artist_name)) {
            return true;
        }
        ESP_LOGE(TAG, "Opus stream source failed");
        return false;
    }
    
    // 使用网易云音乐API（返回MP3格式）
    std::string base_url = "https://api.yaohud.cn/api/music/wy";
    std::string key = "4dkuLrG4MJLf0hKsf8y";  // TODO: 替换为实际的API密钥
    
    // 尝试多个n值，从1开始递增，最多尝试5次
    const int max_attempts = 5;
    int n = 1;
    bool success = false;
    
    for (int attempt = 0; attempt < max_attempts && !success; attempt++, n++) {
        std::string full_url = base_url + "?key=" + key + "&msg=" + url_encode(song_name) + "&n=" + std::to_string(n);
        
        ESP_LOGI(TAG, "Attempt %d: Request URL with n=%d: %s", attempt + 1, n, full_url.c_str());
        
        // 使用Board提供的HTTP客户端
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        
        // 设置基本请求头
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "application/json");
        
        // 打开GET连接
        if (!http->Open("GET", full_url)) {
            ESP_LOGE(TAG, "Failed to connect to music API for n=%d", n);
            http->Close();
            continue;  // 尝试下一个n值
        }
        
        // 检查响应状态码
        int status_code = http->GetStatusCode();
        if (status_code != 200) {
            ESP_LOGW(TAG, "HTTP GET failed with status code: %d for n=%d, trying next...", status_code, n);
            http->Close();
            continue;  // 尝试下一个n值
        }
        
        // 读取响应数据
        last_downloaded_data_ = http->ReadAll();
        http->Close();
        
        ESP_LOGI(TAG, "HTTP GET Status = %d, content_length = %d for n=%d", status_code, last_downloaded_data_.length(), n);
        ESP_LOGD(TAG, "Complete music details response: %s", last_downloaded_data_.c_str());
        
        // 简单的认证响应检查（可选）
        if (last_downloaded_data_.find("ESP32动态密钥验证失败") != std::string::npos) {
            ESP_LOGE(TAG, "Authentication failed for song: %s", song_name.c_str());
            return false;
        }
        
        if (!last_downloaded_data_.empty()) {
            // 解析响应JSON以提取音频URL
            cJSON* response_json = cJSON_Parse(last_downloaded_data_.c_str());
            if (response_json) {
                // 提取关键信息 - 适配新API格式
                cJSON* code = cJSON_GetObjectItem(response_json, "code");
                if (!cJSON_IsNumber(code) || code->valueint != 200) {
                    ESP_LOGW(TAG, "API returned error code: %d for n=%d, trying next...", code ? code->valueint : -1, n);
                    cJSON_Delete(response_json);
                    continue;  // 尝试下一个n值
                }
                
                cJSON* data = cJSON_GetObjectItem(response_json, "data");
                if (!cJSON_IsObject(data)) {
                    ESP_LOGW(TAG, "Missing 'data' object in response for n=%d, trying next...", n);
                    cJSON_Delete(response_json);
                    continue;  // 尝试下一个n值
                }
                
                // 提取网易云音乐API的关键信息
                cJSON* name = cJSON_GetObjectItem(data, "name");          // 歌曲名
                cJSON* artist = cJSON_GetObjectItem(data, "songname");    // 歌手名
                cJSON* album = cJSON_GetObjectItem(data, "album");        // 专辑名
                cJSON* audio_url = cJSON_GetObjectItem(data, "url");      // 优先使用url字段（可能需要重定向）
                cJSON* music_url = cJSON_GetObjectItem(data, "musicurl"); // 备用：直接音频流地址
                cJSON* lyric_url = cJSON_GetObjectItem(data, "lrc");      // 歌词URL
                
                if (cJSON_IsString(name)) {
                    ESP_LOGI(TAG, "Song: %s", name->valuestring);
                }
                if (cJSON_IsString(artist)) {
                    ESP_LOGI(TAG, "Artist: %s", artist->valuestring);
                }
                if (cJSON_IsString(album)) {
                    ESP_LOGI(TAG, "Album: %s", album->valuestring);
                }
                
                // 网易云的url字段直接是MP3格式，优先使用
                // 如果为空或失败，则使用musicurl作为备用
                if (cJSON_IsString(audio_url) && audio_url->valuestring && strlen(audio_url->valuestring) > 0) {
                    current_music_url_ = std::string(audio_url->valuestring);
                    ESP_LOGI(TAG, "Using NetEase url field: %s", current_music_url_.c_str());
                } else if (cJSON_IsString(music_url) && music_url->valuestring && strlen(music_url->valuestring) > 0) {
                    current_music_url_ = std::string(music_url->valuestring);
                    ESP_LOGI(TAG, "Fallback to musicurl field: %s", current_music_url_.c_str());
                } else {
                    ESP_LOGW(TAG, "Both url and musicurl fields are empty for n=%d, trying next...", n);
                    cJSON_Delete(response_json);
                    continue;  // 尝试下一个n值
                }
                
                // 验证音频URL是否有效（检查是否404或返回HTML）
                if (!current_music_url_.empty()) {
                    ESP_LOGI(TAG, "Validating audio URL for n=%d...", n);
                    auto validate_http = network->CreateHttp(0);
                    validate_http->SetHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/91.0.4472.124 Safari/537.36");
                    validate_http->SetHeader("Accept", "*/*");
                    validate_http->SetHeader("Range", "bytes=0-127");  // 只请求前128字节验证
                    
                    std::string validate_url = current_music_url_;
                    int redirect_count = 0;
                    const int max_redirects = 5;
                    
                    if (!validate_http->Open("GET", validate_url)) {
                        ESP_LOGW(TAG, "Failed to validate audio URL for n=%d, trying next...", n);
                        cJSON_Delete(response_json);
                        validate_http->Close();
                        continue;  // 尝试下一个n值
                    }
                    
                    int validate_status = validate_http->GetStatusCode();
                    
                    // 处理重定向
                    while ((validate_status == 301 || validate_status == 302 || validate_status == 303 || 
                            validate_status == 307 || validate_status == 308) && redirect_count < max_redirects) {
                        std::string redirect_url = validate_http->GetResponseHeader("Location");
                        if (redirect_url.empty()) {
                            ESP_LOGW(TAG, "Redirect response missing Location header for n=%d", n);
                            break;
                        }
                        
                        validate_url = redirect_url;
                        redirect_count++;
                        ESP_LOGI(TAG, "Validation redirect #%d to: %s", redirect_count, validate_url.c_str());
                        
                        validate_http->Close();
                        validate_http->SetHeader("User-Agent", "Mozilla/5.0");
                        validate_http->SetHeader("Accept", "*/*");
                        validate_http->SetHeader("Range", "bytes=0-127");
                        
                        if (!validate_http->Open("GET", validate_url)) {
                            ESP_LOGW(TAG, "Failed to connect to redirected URL for n=%d", n);
                            break;
                        }
                        validate_status = validate_http->GetStatusCode();
                    }
                    
                    // 检查状态码
                    if (validate_status == 404) {
                        ESP_LOGW(TAG, "Audio URL returned 404 (no copyright) for n=%d, trying next...", n);
                        validate_http->Close();
                        cJSON_Delete(response_json);
                        continue;  // 尝试下一个n值
                    } else if (validate_status >= 400 && validate_status < 600) {
                        ESP_LOGW(TAG, "Audio URL validation failed with status %d for n=%d, trying next...", validate_status, n);
                        validate_http->Close();
                        cJSON_Delete(response_json);
                        continue;  // 尝试下一个n值
                    }
                    
                    // 读取前128字节检查文件头
                    char header_buffer[128];
                    int bytes_read = validate_http->Read(header_buffer, 128);
                    validate_http->Close();
                    
                    if (bytes_read <= 0) {
                        ESP_LOGW(TAG, "Failed to read audio data for n=%d (bytes_read=%d), trying next...", n, bytes_read);
                        cJSON_Delete(response_json);
                        continue;  // 尝试下一个n值
                    }
                    
                    // 检查是否是HTML内容（404页面通常返回HTML）
                    if (bytes_read >= 5) {
                        // 检查HTML标签：<!DOC, <html, <HTML等
                        if (memcmp(header_buffer, "<!DOC", 5) == 0 ||
                            memcmp(header_buffer, "<html", 5) == 0 ||
                            memcmp(header_buffer, "<HTML", 5) == 0 ||
                            memcmp(header_buffer, "<?xml", 5) == 0) {
                            ESP_LOGW(TAG, "Audio URL returned HTML content (likely 404 page) for n=%d, trying next...", n);
                            ESP_LOGW(TAG, "First 5 bytes: %02X %02X %02X %02X %02X", 
                                    (unsigned char)header_buffer[0], (unsigned char)header_buffer[1],
                                    (unsigned char)header_buffer[2], (unsigned char)header_buffer[3],
                                    (unsigned char)header_buffer[4]);
                            cJSON_Delete(response_json);
                            continue;  // 尝试下一个n值
                        }
                    }
                    
                    ESP_LOGI(TAG, "Audio URL validation passed for n=%d (first bytes: %02X %02X %02X %02X)", n,
                            (unsigned char)header_buffer[0], (unsigned char)header_buffer[1],
                            (unsigned char)header_buffer[2], (unsigned char)header_buffer[3]);
                    
                    // URL验证成功，开始播放
                    ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986/1074768087");
                    ESP_LOGI(TAG, "该源码固件使用作者付费秘钥与服务器,纯为爱发电，感谢大家支持!");
                    ESP_LOGI(TAG, "Audio URL validated successfully for n=%d, starting playback", n);
                    ESP_LOGI(TAG, "Starting streaming playback for: %s", song_name.c_str());
                    song_name_displayed_ = false;  // 重置歌名显示标志
                    StartStreaming(current_music_url_);
                    
                    // 处理网易云歌词URL
                    if (cJSON_IsString(lyric_url) && lyric_url->valuestring && strlen(lyric_url->valuestring) > 0) {
                        // 直接使用完整的歌词URL
                        current_lyric_url_ = std::string(lyric_url->valuestring);
                        
                        // 根据显示模式决定是否启动歌词
                        if (display_mode_ == DISPLAY_MODE_LYRICS) {
                            ESP_LOGI(TAG, "Loading lyrics for: %s (lyrics display mode)", song_name.c_str());
                            
                            // 启动歌词下载和显示
                            if (is_lyric_running_) {
                                is_lyric_running_ = false;
                                if (lyric_thread_.joinable()) {
                                    lyric_thread_.join();
                                }
                            }
                            
                            is_lyric_running_ = true;
                            current_lyric_index_ = -1;
                            lyrics_.clear();
                            
                            lyric_thread_ = std::thread(&Esp32Music::LyricDisplayThread, this);
                        } else {
                            ESP_LOGI(TAG, "Lyric URL found but spectrum display mode is active, skipping lyrics");
                        }
                    } else {
                        ESP_LOGW(TAG, "No lyric URL found for this song");
                    }
                    
                    cJSON_Delete(response_json);
                    success = true;  // 标记成功
                    return true;
                } else {
                    ESP_LOGW(TAG, "Music URL is empty after processing for n=%d", n);
                    cJSON_Delete(response_json);
                    continue;  // 尝试下一个n值
                }
            } else {
                ESP_LOGW(TAG, "Failed to parse JSON response for n=%d", n);
                continue;  // 尝试下一个n值
            }
        } else {
            ESP_LOGW(TAG, "Empty response from music API for n=%d", n);
            continue;  // 尝试下一个n值
        }
    }
    
    // 所有尝试都失败
    if (!success) {
        ESP_LOGE(TAG, "Failed to find playable music after %d attempts", max_attempts);
        return false;
    }
    
    return false;
}



bool Esp32Music::TryQqMusicLyric(const std::string& song_name, int n) {
    ESP_LOGI(TAG, "Trying QQ lyric API (n=%d)", n);

    if (song_name.empty()) {
        ESP_LOGW(TAG, "QQ lyric query is empty");
        return false;
    }
    if (n < 1) {
        n = 1;
    }

    std::string full_url = "https://api.yaohud.cn/api/music/qq?key=4dkuLrG4MJLf0hKsf8y&msg=" +
                           url_encode(song_name) + "&n=" + std::to_string(n);

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        ESP_LOGE(TAG, "Network instance is null");
        return false;
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGE(TAG, "Failed to create HTTP client for music stream");
        return false;
    }
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "application/json");

    if (!http->Open("GET", full_url)) {
        ESP_LOGE(TAG, "Failed to connect to QQ lyric API");
        return false;
    }

    int status_code = http->GetStatusCode();
    if (status_code != 200) {
        ESP_LOGE(TAG, "QQ lyric API HTTP failed: %d", status_code);
        http->Close();
        return false;
    }

    std::string response = http->ReadAll();
    http->Close();
    if (response.empty()) {
        ESP_LOGW(TAG, "QQ lyric API response is empty");
        return false;
    }

    cJSON* response_json = cJSON_Parse(response.c_str());
    if (!response_json) {
        ESP_LOGE(TAG, "Failed to parse QQ lyric JSON");
        return false;
    }

    cJSON* code = cJSON_GetObjectItem(response_json, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 200) {
        ESP_LOGI(TAG, "QQ lyric API returned code: %d", code ? code->valueint : -1);
        cJSON_Delete(response_json);
        return false;
    }

    cJSON* data = cJSON_GetObjectItem(response_json, "data");
    if (!cJSON_IsObject(data)) {
        ESP_LOGW(TAG, "QQ lyric API missing data object");
        cJSON_Delete(response_json);
        return false;
    }

    cJSON* vip_lrc = cJSON_GetObjectItem(data, "viplrc");
    if (!cJSON_IsString(vip_lrc) || !vip_lrc->valuestring || strlen(vip_lrc->valuestring) == 0) {
        ESP_LOGW(TAG, "QQ lyric API missing viplrc");
        cJSON_Delete(response_json);
        return false;
    }

    current_lyric_url_ = std::string(vip_lrc->valuestring);
    ESP_LOGI(TAG, "QQ lyric URL: %s", current_lyric_url_.c_str());

    if (display_mode_ == DISPLAY_MODE_LYRICS) {
        is_lyric_running_ = false;
        if (lyric_thread_.joinable()) {
            lyric_thread_.join();
        }

        {
            std::lock_guard<std::mutex> lock(lyrics_mutex_);
            lyrics_.clear();
            current_lyric_index_ = -1;
        }

        is_lyric_running_ = true;
        lyric_thread_ = std::thread(&Esp32Music::LyricDisplayThread, this);
    }

    cJSON_Delete(response_json);
    return true;
}

bool Esp32Music::TryOpusStreamMusic(const std::string& song_name, const std::string& artist_name) {
    const std::string base_url = "http://47.83.123.58:3000";
    std::string keyword = song_name;
    if (!artist_name.empty()) {
        keyword += " " + artist_name;
    }

    std::string request_url = base_url + "/api/transcode-and-stream?source=QQ&keyword=" +
                              url_encode(keyword) + "&bitrate=16k";
    ESP_LOGI(TAG, "Opus stream request: %s", request_url.c_str());

    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        ESP_LOGE(TAG, "Network instance is null");
        return false;
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGE(TAG, "Failed to create HTTP client for music stream");
        return false;
    }
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "application/json");

    if (!http->Open("GET", request_url)) {
        ESP_LOGE(TAG, "Failed to connect to opus stream API");
        return false;
    }

    int status_code = http->GetStatusCode();
    if (status_code != 200) {
        ESP_LOGE(TAG, "Opus stream API HTTP failed: %d", status_code);
        http->Close();
        return false;
    }

    last_downloaded_data_ = http->ReadAll();
    http->Close();
    if (last_downloaded_data_.empty()) {
        ESP_LOGW(TAG, "Opus stream API returned empty response");
        return false;
    }

    cJSON* response_json = cJSON_Parse(last_downloaded_data_.c_str());
    if (!response_json) {
        ESP_LOGE(TAG, "Failed to parse opus stream JSON");
        return false;
    }

    cJSON* code = cJSON_GetObjectItem(response_json, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 200) {
        ESP_LOGI(TAG, "Opus stream API returned code: %d", code ? code->valueint : -1);
        cJSON_Delete(response_json);
        return false;
    }

    std::string stream_name_for_playback = song_name;
    cJSON* song_info = cJSON_GetObjectItem(response_json, "songInfo");
    if (cJSON_IsObject(song_info)) {
        cJSON* api_song_name = cJSON_GetObjectItem(song_info, "name");
        if (cJSON_IsString(api_song_name) && api_song_name->valuestring &&
            strlen(api_song_name->valuestring) > 0) {
            stream_name_for_playback = api_song_name->valuestring;
        }
    }

    if (stream_name_for_playback.empty()) {
        ESP_LOGE(TAG, "Opus stream response missing song name");
        cJSON_Delete(response_json);
        return false;
    }

    std::string resolved_stream_url =
        base_url + "/api/stream/" + url_encode_path_segment(stream_name_for_playback) + ".opus";

    current_music_url_ = resolved_stream_url;
    ESP_LOGI(TAG, "Resolved opus stream URL: %s", current_music_url_.c_str());

    song_name_displayed_ = false;
    StartStreaming(current_music_url_);

    if (!TryQqMusicLyric(song_name, 1)) {
        ESP_LOGW(TAG, "QQ lyric API unavailable for opus stream source");
        current_lyric_url_.clear();
    }

    cJSON_Delete(response_json);
    return true;
}

std::string Esp32Music::GetDownloadResult() {
    return last_downloaded_data_;
}

// 开始流式播放
bool Esp32Music::StartStreaming(const std::string& music_url) {
    if (music_url.empty()) {
        ESP_LOGE(TAG, "Music URL is empty");
        return false;
    }

    // 任何新流开始前都先停止旧歌词线程，避免切换到电台后继续滚动旧歌词。
    if (is_lyric_running_) {
        is_lyric_running_ = false;
    }
    if (lyric_thread_.joinable()) {
        lyric_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(lyrics_mutex_);
        lyrics_.clear();
        current_lyric_index_ = -1;
    }
    current_lyric_url_.clear();
    
    // Keep the effective URL in member state for DownloadAudioStream().
    current_music_url_ = music_url;
    ESP_LOGD(TAG, "Starting streaming for URL: %s", music_url.c_str());
    
    // 停止之前的播放和下载
    is_downloading_ = false;
    is_playing_ = false;
    InterruptActiveStreamHttp();
    // Unblock any waiting opus decode-queue producers before joining threads.
    Application::GetInstance().GetAudioService().ResetDecoder();
    
    // 等待之前的线程完全结束
    if (download_thread_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();  // 通知线程退出
        }
        download_thread_.join();
    }
    if (play_thread_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();  // 通知线程退出
        }
        play_thread_.join();
    }
    
    // 清空缓冲区
    audio_format_ = AUDIO_FORMAT_UNKNOWN;
    Application::GetInstance().GetAudioService().ResetDecoder();
    ClearAudioBuffer();
    
    // 配置线程栈大小以避免栈溢出
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 8192;  // 8KB栈大小
    cfg.prio = 5;           // 中等优先级
    cfg.thread_name = "audio_stream";
    esp_pthread_set_cfg(&cfg);
    
    // 开始下载/播放线程
    try {
        is_downloading_ = true;
        download_thread_ = std::thread(&Esp32Music::DownloadAudioStream, this);

        is_playing_ = true;
        play_thread_ = std::thread(&Esp32Music::PlayAudioStream, this);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Failed to start streaming threads: %s", e.what());
        is_downloading_ = false;
        is_playing_ = false;
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();
        }
        if (download_thread_.joinable()) {
            download_thread_.join();
        }
        if (play_thread_.joinable()) {
            play_thread_.join();
        }
        return false;
    }
    
    ESP_LOGI(TAG, "Streaming threads started successfully");
    
    return true;
}

// 停止流式播放
bool Esp32Music::StopStreaming() {
    ESP_LOGI(TAG, "Stopping music streaming - current state: downloading=%d, playing=%d",
             is_downloading_.load(), is_playing_.load());

    ResetSampleRate();

    bool was_active = is_playing_.load() || is_downloading_.load();

    is_downloading_ = false;
    is_playing_ = false;
    is_lyric_running_ = false;
    song_name_displayed_ = false;

    {
        std::lock_guard<std::mutex> lock(lyrics_mutex_);
        lyrics_.clear();
        current_lyric_index_ = -1;
    }
    current_lyric_url_.clear();

    InterruptActiveStreamHttp();

    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
    // Reset decoder early so PushPacketToDecodeQueue(wait=true) waiters can exit quickly.
    Application::GetInstance().GetAudioService().ResetDecoder();

    if (download_thread_.joinable()) {
        download_thread_.join();
        ESP_LOGI(TAG, "Download thread joined in StopStreaming");
    }

    if (play_thread_.joinable()) {
        play_thread_.join();
        ESP_LOGI(TAG, "Play thread joined in StopStreaming");
    }

    if (lyric_thread_.joinable()) {
        lyric_thread_.join();
    }

    ClearAudioBuffer();

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display) {
        display->SetMusicInfo("");
        if (display_mode_ == DISPLAY_MODE_SPECTRUM) {
            display->stopFft();
            ESP_LOGI(TAG, "Stopped FFT display in StopStreaming (spectrum mode)");
        } else {
            ESP_LOGI(TAG, "Not in spectrum mode, skipping FFT stop in StopStreaming");
        }
    }

    if (!was_active) {
        ESP_LOGW(TAG, "No streaming in progress");
    }
    ESP_LOGI(TAG, "Music streaming stopped");
    return true;
}

void Esp32Music::SetActiveStreamHttp(Http* http) {
    std::lock_guard<std::mutex> lock(stream_http_mutex_);
    active_stream_http_ = http;
}

void Esp32Music::ClearActiveStreamHttp(Http* http) {
    std::lock_guard<std::mutex> lock(stream_http_mutex_);
    if (active_stream_http_ == http) {
        active_stream_http_ = nullptr;
    }
}

void Esp32Music::InterruptActiveStreamHttp() {
    std::lock_guard<std::mutex> lock(stream_http_mutex_);
    Http* http = active_stream_http_;
    if (http != nullptr) {
        ESP_LOGI(TAG, "Interrupt active stream HTTP connection");
        http->Close();
        active_stream_http_ = nullptr;
    }
}

void Esp32Music::DownloadAudioStream() {
    ESP_LOGD(TAG, "Starting audio stream download from: %s", current_music_url_.c_str());

    auto notify_download_stopped = [this]() {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    };
    
    // 验证URL有效性
    if (current_music_url_.empty() || current_music_url_.find("http") != 0) {
        ESP_LOGE(TAG, "Invalid URL format: %s", current_music_url_.c_str());
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }
    
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        ESP_LOGE(TAG, "Network instance is null");
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }
    auto http = network->CreateHttp(0);
    if (!http) {
        ESP_LOGE(TAG, "Failed to create HTTP client for music stream");
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }

    SetActiveStreamHttp(http.get());
    struct ActiveHttpGuard {
        Esp32Music* self;
        Http* http;
        ~ActiveHttpGuard() {
            self->ClearActiveStreamHttp(http);
        }
    } active_http_guard{this, http.get()};
    
    // 设置完整的请求头，模拟浏览器访问
    http->SetHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/91.0.4472.124 Safari/537.36");
    http->SetHeader("Accept", "*/*");
    http->SetHeader("Accept-Language", "zh-CN,zh;q=0.9,en;q=0.8");
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("Icy-MetaData", "0");
    http->SetHeader("Connection", "keep-alive");
    http->SetHeader("Referer", "https://music.163.com/");
    
    if (!http->Open("GET", current_music_url_)) {
        ESP_LOGE(TAG, "Failed to connect to music stream URL");
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }
    
    int status_code = http->GetStatusCode();
    // 处理重定向状态码 (301, 302, 303, 307, 308)
    int redirect_count = 0;
    const int max_redirects = 5;
    std::string current_url = current_music_url_;
    
    while ((status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 || status_code == 308) 
           && redirect_count < max_redirects) {
        // 获取重定向URL
        std::string redirect_url = http->GetResponseHeader("Location");
        if (redirect_url.empty()) {
            ESP_LOGE(TAG, "Redirect response missing Location header");
            http->Close();
            is_downloading_ = false;
            notify_download_stopped();
            return;
        }
        
        // 更新当前URL
        current_url = redirect_url;
        redirect_count++;
        
        ESP_LOGI(TAG, "Following redirect #%d to: %s", redirect_count, current_url.c_str());
        
        // 关闭当前连接并打开新连接
        http->Close();
        if (!http->Open("GET", current_url)) {
            ESP_LOGE(TAG, "Failed to connect to redirected URL: %s", current_url.c_str());
            is_downloading_ = false;
            notify_download_stopped();
            return;
        }
        
        status_code = http->GetStatusCode();
    }
    
    if (redirect_count >= max_redirects) {
        ESP_LOGE(TAG, "Too many redirects (>%d), giving up", max_redirects);
        http->Close();
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }
    
    if (status_code != 200 && status_code != 206) {  // 206 for partial content
        ESP_LOGE(TAG, "HTTP GET failed with status code: %d", status_code);
        http->Close();
        is_downloading_ = false;
        notify_download_stopped();
        return;
    }
    
    ESP_LOGI(TAG, "Started downloading audio stream, status: %d", status_code);

    auto parse_positive_int_header = [](const std::string& header_value) -> int {
        if (header_value.empty()) {
            return 0;
        }
        size_t pos = 0;
        while (pos < header_value.size() && (header_value[pos] == ' ' || header_value[pos] == '\t')) {
            ++pos;
        }
        int value = 0;
        for (; pos < header_value.size(); ++pos) {
            char ch = header_value[pos];
            if (ch < '0' || ch > '9') {
                break;
            }
            value = (value * 10) + (ch - '0');
            if (value > 1024 * 1024) {
                return 0;
            }
        }
        return value > 0 ? value : 0;
    };

    int icy_meta_interval = parse_positive_int_header(http->GetResponseHeader("icy-metaint"));
    if (icy_meta_interval <= 0) {
        icy_meta_interval = parse_positive_int_header(http->GetResponseHeader("Icy-MetaInt"));
    }
    if (icy_meta_interval > 0) {
        ESP_LOGI(TAG, "ICY metadata detected (metaint=%d), enabling metadata filter", icy_meta_interval);
    }

    // 分块读取音频数据
    const size_t chunk_size = 4096;  // 4KB每块
    char buffer[chunk_size];
    size_t total_downloaded = 0;
    size_t icy_audio_bytes_until_metadata = icy_meta_interval > 0 ? static_cast<size_t>(icy_meta_interval) : 0;
    size_t icy_metadata_bytes_remaining = 0;
    std::vector<uint8_t> filtered_chunk;
    filtered_chunk.reserve(chunk_size);
    
    while (is_downloading_ && is_playing_) {
        int bytes_read = http->Read(buffer, chunk_size);
        if (bytes_read < 0) {
            ESP_LOGE(TAG, "Failed to read audio data: error code %d", bytes_read);
            break;
        }
        if (bytes_read == 0) {
            ESP_LOGI(TAG, "Audio stream download completed, total: %d bytes", total_downloaded);
            break;
        }
        
        const uint8_t* payload_ptr = reinterpret_cast<const uint8_t*>(buffer);
        size_t payload_size = static_cast<size_t>(bytes_read);

        if (icy_meta_interval > 0) {
            filtered_chunk.clear();
            size_t cursor = 0;
            const size_t bytes_available = static_cast<size_t>(bytes_read);
            while (cursor < bytes_available) {
                if (icy_metadata_bytes_remaining > 0) {
                    size_t skip = std::min(icy_metadata_bytes_remaining, bytes_available - cursor);
                    cursor += skip;
                    icy_metadata_bytes_remaining -= skip;
                    if (icy_metadata_bytes_remaining == 0) {
                        icy_audio_bytes_until_metadata = static_cast<size_t>(icy_meta_interval);
                    }
                    continue;
                }

                if (icy_audio_bytes_until_metadata == 0) {
                    uint8_t metadata_len = static_cast<uint8_t>(buffer[cursor]);
                    cursor++;
                    icy_metadata_bytes_remaining = static_cast<size_t>(metadata_len) * 16;
                    if (icy_metadata_bytes_remaining == 0) {
                        icy_audio_bytes_until_metadata = static_cast<size_t>(icy_meta_interval);
                    }
                    continue;
                }

                size_t to_copy = std::min(icy_audio_bytes_until_metadata, bytes_available - cursor);
                if (to_copy > 0) {
                    const uint8_t* audio_begin = reinterpret_cast<const uint8_t*>(buffer) + cursor;
                    filtered_chunk.insert(filtered_chunk.end(), audio_begin, audio_begin + to_copy);
                    cursor += to_copy;
                    icy_audio_bytes_until_metadata -= to_copy;
                }
            }

            if (filtered_chunk.empty()) {
                continue;
            }
            payload_ptr = filtered_chunk.data();
            payload_size = filtered_chunk.size();
        }

        // 打印数据块信息
        // ESP_LOGI(TAG, "Downloaded chunk: %d bytes at offset %d", bytes_read, total_downloaded);

        // 安全地打印数据块的十六进制内容（前16字节）
        if (payload_size >= 16) {
            // ESP_LOGI(TAG, "Data: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X ...", 
            //         (unsigned char)buffer[0], (unsigned char)buffer[1], (unsigned char)buffer[2], (unsigned char)buffer[3],
            //         (unsigned char)buffer[4], (unsigned char)buffer[5], (unsigned char)buffer[6], (unsigned char)buffer[7],
            //         (unsigned char)buffer[8], (unsigned char)buffer[9], (unsigned char)buffer[10], (unsigned char)buffer[11],
            //         (unsigned char)buffer[12], (unsigned char)buffer[13], (unsigned char)buffer[14], (unsigned char)buffer[15]);
        } else {
            ESP_LOGI(TAG, "Data chunk too small: %d bytes", static_cast<int>(payload_size));
        }
        
        // 尝试检测文件格式（检查文件头）
        if (total_downloaded == 0 && payload_size >= 8) {
            // M4A/MP4格式检测：检查ftyp box
            if (memcmp(payload_ptr + 4, "ftyp", 4) == 0) {
                ESP_LOGI(TAG, "Detected M4A/MP4 file (ftyp box)");
                audio_format_ = AUDIO_FORMAT_M4A;
            }
            // MP3格式检测
            else if (memcmp(payload_ptr, "ID3", 3) == 0) {
                ESP_LOGI(TAG, "Detected MP3 file with ID3 tag");
                audio_format_ = AUDIO_FORMAT_MP3;
            } else if (payload_ptr[0] == 0xFF && (payload_ptr[1] & 0xE0) == 0xE0) {
                ESP_LOGI(TAG, "Detected MP3 file header");
                audio_format_ = AUDIO_FORMAT_MP3;
            }
            // 其他格式
            else if (memcmp(payload_ptr, "RIFF", 4) == 0) {
                ESP_LOGI(TAG, "Detected WAV file");
                audio_format_ = AUDIO_FORMAT_WAV;
            } else if (memcmp(payload_ptr, "fLaC", 4) == 0) {
                ESP_LOGI(TAG, "Detected FLAC file");
                audio_format_ = AUDIO_FORMAT_FLAC;
            } else if (memcmp(payload_ptr, "OggS", 4) == 0) {
                ESP_LOGI(TAG, "Detected OGG file");
                audio_format_ = AUDIO_FORMAT_OGG;
            } else {
                ESP_LOGI(TAG, "Unknown audio format, first 8 bytes: %02X %02X %02X %02X %02X %02X %02X %02X", 
                        (unsigned char)payload_ptr[0], (unsigned char)payload_ptr[1], 
                        (unsigned char)payload_ptr[2], (unsigned char)payload_ptr[3],
                        (unsigned char)payload_ptr[4], (unsigned char)payload_ptr[5],
                        (unsigned char)payload_ptr[6], (unsigned char)payload_ptr[7]);
                if (is_radio_stream_.load()) {
                    ESP_LOGI(TAG, "Radio stream format fallback: treat as MP3");
                    audio_format_ = AUDIO_FORMAT_MP3;
                } else {
                    audio_format_ = AUDIO_FORMAT_UNKNOWN;
                }
            }
        }
        
        // 创建音频数据块
        uint8_t* chunk_data = (uint8_t*)heap_caps_malloc(payload_size, MALLOC_CAP_SPIRAM);
        if (!chunk_data) {
            ESP_LOGE(TAG, "Failed to allocate memory for audio chunk");
            break;
        }
        memcpy(chunk_data, payload_ptr, payload_size);
        
        // 等待缓冲区有空间
        {
            std::unique_lock<std::mutex> lock(buffer_mutex_);
            auto drop_oldest_chunk = [this]() {
                if (audio_buffer_.empty()) {
                    return;
                }
                AudioChunk stale_chunk = audio_buffer_.front();
                audio_buffer_.pop();
                if (stale_chunk.data) {
                    heap_caps_free(stale_chunk.data);
                }
                if (buffer_size_ >= stale_chunk.size) {
                    buffer_size_ -= stale_chunk.size;
                } else {
                    buffer_size_ = 0;
                }
            };

            if (is_radio_stream_.load()) {
                const size_t target_buffer_size = MAX_BUFFER_SIZE / 2;
                while (buffer_size_ + payload_size > MAX_BUFFER_SIZE && !audio_buffer_.empty()) {
                    drop_oldest_chunk();
                }
                while (buffer_size_ > target_buffer_size && !audio_buffer_.empty()) {
                    drop_oldest_chunk();
                }
            } else {
                buffer_cv_.wait(lock, [this, payload_size] {
                    return (buffer_size_ + payload_size) <= MAX_BUFFER_SIZE || !is_downloading_;
                });
            }

            if (is_downloading_) {
                if (buffer_size_ + payload_size > MAX_BUFFER_SIZE) {
                    // Racy stop or temporary overflow guard: drop this chunk safely.
                    heap_caps_free(chunk_data);
                } else {
                    audio_buffer_.push(AudioChunk(chunk_data, payload_size));
                    buffer_size_ += payload_size;
                    total_downloaded += payload_size;

                    // Notify playback thread that new data is available.
                    buffer_cv_.notify_one();

                    if (total_downloaded % (256 * 1024) == 0) {  // Log progress every 256 KB.
                        ESP_LOGI(TAG, "Downloaded %d bytes, buffer size: %d", total_downloaded, buffer_size_);
                    }
                }
            } else {
                heap_caps_free(chunk_data);
                break;
            }
        }
    }
    
    http->Close();
    is_downloading_ = false;
    
    // 通知播放线程下载完成
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
    
    ESP_LOGI(TAG, "Audio stream download thread finished");
}

// 流式播放音频数据
void Esp32Music::PlayAudioStream() {
    ESP_LOGI(TAG, "Starting audio stream playback");
    
    // 初始化时间跟踪变量
    current_play_time_ms_ = 0;
    last_frame_time_ms_ = 0;
    total_frames_decoded_ = 0;
    
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec || !codec->output_enabled()) {
        ESP_LOGE(TAG, "Audio codec not available or not enabled");
        is_playing_ = false;
        return;
    }
    
    if (audio_format_ != AUDIO_FORMAT_OGG && !mp3_decoder_initialized_) {
        ESP_LOGE(TAG, "MP3 decoder not initialized");
        is_playing_ = false;
        return;
    }
    
    // 检查M4A解码器是否已初始化
    if (audio_format_ == AUDIO_FORMAT_M4A && !m4a_decoder_initialized_) {
        ESP_LOGE(TAG, "M4A decoder not initialized");
        is_playing_ = false;
        return;
    }
    
    // 等待缓冲区有足够数据开始播放
    {
        std::unique_lock<std::mutex> lock(buffer_mutex_);
        buffer_cv_.wait(lock, [this] { 
            return buffer_size_ >= MIN_BUFFER_SIZE || !is_downloading_ || !is_playing_;
        });
        if (!is_playing_) {
            ESP_LOGI(TAG, "Playback startup aborted");
            return;
        }
        if (buffer_size_ == 0 && !is_downloading_) {
            ESP_LOGW(TAG, "No buffered audio after download stopped, abort playback startup");
            is_playing_ = false;
            return;
        }
    }
    
    ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986/1074768087");
    ESP_LOGI(TAG, "Starting playback with buffer size: %d", buffer_size_);
    
    size_t total_played = 0;
    int decode_error_count = 0;
    uint8_t* mp3_input_buffer = nullptr;
    int bytes_left = 0;
    uint8_t* read_ptr = nullptr;
    
    // 分配MP3输入缓冲区
    mp3_input_buffer = (uint8_t*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!mp3_input_buffer) {
        ESP_LOGE(TAG, "Failed to allocate MP3 input buffer");
        is_playing_ = false;
        return;
    }
    
    // 标记是否已经处理过ID3标签或M4A容器头
    bool id3_processed = false;
    bool m4a_container_skipped = false;
    auto& audio_service = Application::GetInstance().GetAudioService();

    static constexpr int kOpusFrameDurationMs = 20;
    static constexpr size_t kMaxOggParserBufferSize = 16 * 1024;
    static constexpr size_t kMaxOpusPacketSize = 4096;

    auto normalize_opus_decode_sample_rate = [](int sample_rate) -> int {
        switch (sample_rate) {
            case 8000:
            case 12000:
            case 16000:
            case 24000:
            case 48000:
                return sample_rate;
            default:
                return 16000;
        }
    };

    auto get_preferred_opus_decode_sample_rate = [&]() -> int {
        if (!codec) {
            return 16000;
        }
        return normalize_opus_decode_sample_rate(codec->output_sample_rate());
    };

    std::vector<uint8_t> ogg_stream_buffer;
    std::vector<uint8_t> ogg_packet_buffer;
    bool ogg_seen_opus_head = false;
    bool ogg_seen_opus_tags = false;
    bool ogg_drop_current_packet = false;
    int ogg_decode_sample_rate = get_preferred_opus_decode_sample_rate();
    bool ogg_mode_initialized = false;
    bool requested_close_listening_session = false;

    auto process_complete_ogg_packet = [&](const uint8_t* pkt_ptr, size_t pkt_len) -> int {
        if (!is_playing_) {
            return 0;
        }
        if (!pkt_ptr || pkt_len == 0) {
            return 0;
        }

        if (!ogg_seen_opus_head) {
            if (pkt_len >= 8 && memcmp(pkt_ptr, "OpusHead", 8) == 0) {
                ogg_seen_opus_head = true;
                int header_sample_rate = 48000;
                if (pkt_len >= 16) {
                    header_sample_rate = pkt_ptr[12] |
                        (pkt_ptr[13] << 8) |
                        (pkt_ptr[14] << 16) |
                        (pkt_ptr[15] << 24);
                }
                int header_decode_rate = normalize_opus_decode_sample_rate(header_sample_rate);
                ogg_decode_sample_rate = get_preferred_opus_decode_sample_rate();
                ESP_LOGI(TAG,
                    "OpusHead found, header_sample_rate=%d, header_decode_rate=%d, decode_sample_rate=%d",
                    header_sample_rate, header_decode_rate, ogg_decode_sample_rate);
            }
            return 0;
        }

        if (!ogg_seen_opus_tags) {
            if (pkt_len >= 8 && memcmp(pkt_ptr, "OpusTags", 8) == 0) {
                ogg_seen_opus_tags = true;
                ESP_LOGI(TAG, "OpusTags found, ready for audio packets");
            }
            return 0;
        }

        if (pkt_len > kMaxOpusPacketSize) {
            ESP_LOGW(TAG, "Drop oversized opus packet: %d bytes", (int)pkt_len);
            return 0;
        }

        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = ogg_decode_sample_rate;
        packet->frame_duration = kOpusFrameDurationMs;
        packet->timestamp = 0;
        packet->payload.assign(pkt_ptr, pkt_ptr + pkt_len);

        if (!audio_service.PushPacketToDecodeQueue(std::move(packet), true)) {
            ESP_LOGW(TAG, "Decode queue full, drop opus packet: %d bytes", (int)pkt_len);
            return 0;
        }

        return 1;
    };

    auto process_ogg_chunk = [&](const uint8_t* data, size_t len) -> int {
        if (!data || len == 0) {
            return 0;
        }

        try {
            ogg_stream_buffer.insert(ogg_stream_buffer.end(), data, data + len);
        } catch (const std::bad_alloc&) {
            ESP_LOGE(TAG, "OGG parser buffer allocation failed");
            ogg_stream_buffer.clear();
            ogg_packet_buffer.clear();
            ogg_drop_current_packet = false;
            return -1;
        }

        if (ogg_stream_buffer.size() > kMaxOggParserBufferSize) {
            ESP_LOGW(TAG, "OGG parser buffer too large (%d), reset parser", (int)ogg_stream_buffer.size());
            ogg_stream_buffer.clear();
            ogg_packet_buffer.clear();
            ogg_drop_current_packet = false;
            return 0;
        }

        int packets_pushed = 0;
        size_t offset = 0;
        size_t buffer_len = ogg_stream_buffer.size();

        while (true) {
            size_t pos = (size_t)-1;
            for (size_t i = offset; i + 4 <= buffer_len; ++i) {
                if (ogg_stream_buffer[i] == 'O' &&
                    ogg_stream_buffer[i + 1] == 'g' &&
                    ogg_stream_buffer[i + 2] == 'g' &&
                    ogg_stream_buffer[i + 3] == 'S') {
                    pos = i;
                    break;
                }
            }

            if (pos == (size_t)-1) {
                break;
            }
            offset = pos;

            if (offset + 27 > buffer_len) {
                break;
            }

            uint8_t header_type = ogg_stream_buffer[offset + 5];
            bool page_continued = (header_type & 0x01) != 0;
            uint8_t page_segments = ogg_stream_buffer[offset + 26];
            size_t seg_table_off = offset + 27;
            if (seg_table_off + page_segments > buffer_len) {
                break;
            }

            size_t body_size = 0;
            for (size_t i = 0; i < page_segments; ++i) {
                body_size += ogg_stream_buffer[seg_table_off + i];
            }

            size_t body_off = seg_table_off + page_segments;
            if (body_off + body_size > buffer_len) {
                break;
            }

            if (page_continued && ogg_packet_buffer.empty()) {
                ogg_drop_current_packet = true;
            } else if (!page_continued && !ogg_packet_buffer.empty()) {
                ESP_LOGW(TAG, "Broken OGG continuation, drop partial packet");
                ogg_packet_buffer.clear();
                ogg_drop_current_packet = false;
            }

            size_t cur = body_off;
            bool page_malformed = false;
            for (size_t seg_idx = 0; seg_idx < page_segments; ++seg_idx) {
                uint8_t l = ogg_stream_buffer[seg_table_off + seg_idx];
                if (cur + l > body_off + body_size) {
                    page_malformed = true;
                    break;
                }

                if (!ogg_drop_current_packet && l > 0) {
                    if (ogg_packet_buffer.size() + l > kMaxOpusPacketSize) {
                        ESP_LOGW(TAG, "Opus packet too large, drop current packet");
                        ogg_packet_buffer.clear();
                        ogg_drop_current_packet = true;
                    } else {
                        try {
                            ogg_packet_buffer.insert(ogg_packet_buffer.end(),
                                ogg_stream_buffer.begin() + cur,
                                ogg_stream_buffer.begin() + cur + l);
                        } catch (const std::bad_alloc&) {
                            ESP_LOGE(TAG, "OGG packet buffer allocation failed");
                            ogg_stream_buffer.clear();
                            ogg_packet_buffer.clear();
                            ogg_drop_current_packet = false;
                            return -1;
                        }
                    }
                }

                cur += l;

                if (l < 255) {
                    if (!ogg_drop_current_packet && !ogg_packet_buffer.empty()) {
                        int result = process_complete_ogg_packet(ogg_packet_buffer.data(), ogg_packet_buffer.size());
                        if (result < 0) {
                            return -1;
                        }
                        packets_pushed += result;
                    }
                    ogg_packet_buffer.clear();
                    ogg_drop_current_packet = false;
                }
            }

            if (page_malformed) {
                ESP_LOGW(TAG, "Malformed OGG page, drop page");
                ogg_packet_buffer.clear();
                ogg_drop_current_packet = false;
            }

            offset = body_off + body_size;
        }

        if (offset > 0) {
            ogg_stream_buffer.erase(ogg_stream_buffer.begin(), ogg_stream_buffer.begin() + offset);
        }

        return packets_pushed;
    };

    auto ensure_ogg_mode_initialized = [&]() {
        if (ogg_mode_initialized) {
            return;
        }

        ESP_LOGI(TAG, "OGG/Opus stream playback mode enabled");
        audio_service.ResetDecoder();

        ogg_stream_buffer.clear();
        ogg_packet_buffer.clear();
        ogg_seen_opus_head = false;
        ogg_seen_opus_tags = false;
        ogg_drop_current_packet = false;
        ogg_decode_sample_rate = get_preferred_opus_decode_sample_rate();
        ogg_mode_initialized = true;
    };
    
    while (is_playing_) {
        // 检查设备状态，只有在空闲状态才播放音乐
        auto& app = Application::GetInstance();
        DeviceState current_state = app.GetDeviceState();
        if (current_state == kDeviceStateListening && !requested_close_listening_session) {
            ESP_LOGI(TAG, "Music playback requests closing listening session");
            app.ToggleChatState();
            requested_close_listening_session = true;
        }
        if (current_state == kDeviceStateIdle) {
            requested_close_listening_session = false;
        }        
        // 等小智把话说完了，变成聆听状态之后，马上转成待机状态，进入音乐播放
        if (current_state != kDeviceStateIdle) {
            ESP_LOGD(TAG, "Device state is %d, pausing music playback", current_state);
            // 如果不是空闲状态，暂停播放
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        
        // 设备状态检查通过，显示当前播放的歌名
        if (!song_name_displayed_ && !current_song_name_.empty()) {
            auto& board = Board::GetInstance();
            auto display = board.GetDisplay();
            if (display) {
                std::string formatted_song_name;
                if (is_radio_stream_.load()) {
                    // 电台模式仅显示电台名称
                    formatted_song_name = current_song_name_;
                } else {
                    // 歌曲模式显示标准歌名格式
                    formatted_song_name = "《" + current_song_name_ + "》播放中...";
                }
                display->SetMusicInfo(formatted_song_name.c_str());
                ESP_LOGI(TAG, "Displaying song name: %s", formatted_song_name.c_str());
                song_name_displayed_ = true;
            }

            // 根据显示模式启动相应的显示功能
            if (display) {
                if (display_mode_ == DISPLAY_MODE_SPECTRUM) {
                    display->start();
                    ESP_LOGI(TAG, "Display start() called for spectrum visualization");
                } else {
                    ESP_LOGI(TAG, "Lyrics display mode active, FFT visualization disabled");
                }
            }
        }
        
        // 如果需要更多MP3数据，从缓冲区读取
        if (audio_format_ == AUDIO_FORMAT_OGG) {
            ensure_ogg_mode_initialized();

            AudioChunk chunk;
            {
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                if (audio_buffer_.empty()) {
                    if (!is_downloading_) {
                        ESP_LOGI(TAG, "Opus playback finished, total bytes: %d", (int)total_played);
                        break;
                    }

                    buffer_cv_.wait(lock, [this] { return !audio_buffer_.empty() || !is_downloading_; });
                    if (audio_buffer_.empty()) {
                        continue;
                    }
                }

                chunk = audio_buffer_.front();
                audio_buffer_.pop();
                buffer_size_ -= chunk.size;
                buffer_cv_.notify_one();
            }

            if (chunk.data && chunk.size > 0) {
                int packets = process_ogg_chunk(chunk.data, chunk.size);
                total_played += chunk.size;
                heap_caps_free(chunk.data);
                chunk.data = nullptr;

                if (packets < 0) {
                    ESP_LOGE(TAG, "OGG stream processing failed, abort playback");
                    break;
                }

                if (packets > 0) {
                    total_frames_decoded_ += packets;
                    current_play_time_ms_ += (int64_t)packets * kOpusFrameDurationMs;
                    int buffer_latency_ms = 600;
                    UpdateLyricDisplay(current_play_time_ms_ + buffer_latency_ms);
                }
            }
            continue;
        }

        if (bytes_left < 4096) {  // 保持至少4KB数据用于解码
            AudioChunk chunk;
            
            // 从缓冲区获取音频数据
            {
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                if (audio_buffer_.empty()) {
                    if (!is_downloading_) {
                        // 下载完成且缓冲区为空，播放结束
                        ESP_LOGI(TAG, "Playback finished, total played: %d bytes", total_played);
                        break;
                    }
                    // 等待新数据
                    buffer_cv_.wait(lock, [this] { return !audio_buffer_.empty() || !is_downloading_; });
                    if (audio_buffer_.empty()) {
                        continue;
                    }
                }
                
                chunk = audio_buffer_.front();
                audio_buffer_.pop();
                buffer_size_ -= chunk.size;
                
                // 通知下载线程缓冲区有空间
                buffer_cv_.notify_one();
            }
            
            // 将新数据添加到MP3输入缓冲区
            if (chunk.data && chunk.size > 0) {
                // 移动剩余数据到缓冲区开头
                if (bytes_left > 0 && read_ptr != mp3_input_buffer) {
                    memmove(mp3_input_buffer, read_ptr, bytes_left);
                }
                
                // 检查缓冲区空间
                size_t space_available = 8192 - bytes_left;
                size_t copy_size = std::min(chunk.size, space_available);
                
                // 复制新数据
                memcpy(mp3_input_buffer + bytes_left, chunk.data, copy_size);
                bytes_left += copy_size;
                read_ptr = mp3_input_buffer;
                
                // 释放chunk内存
                heap_caps_free(chunk.data);
            }
        }
        
        // 检查并跳过ID3标签或M4A容器头（在有足够数据时处理）
        if (!id3_processed && bytes_left >= 32) {
            if (audio_format_ == AUDIO_FORMAT_M4A && !m4a_container_skipped) {
                // M4A格式：尝试跳过MP4容器头
                int skip = M4ASkipContainer(&read_ptr, &bytes_left);
                if (skip > 0) {
                    ESP_LOGI(TAG, "Skipped M4A container header: %d bytes", skip);
                } else {
                    ESP_LOGI(TAG, "M4A: Will try to find ADTS frames directly");
                }
                m4a_container_skipped = true;
            } else if (audio_format_ == AUDIO_FORMAT_MP3) {
                // MP3格式：跳过ID3标签
                size_t id3_skip = SkipId3Tag(read_ptr, bytes_left);
                if (id3_skip > 0) {
                    read_ptr += id3_skip;
                    bytes_left -= id3_skip;
                    ESP_LOGI(TAG, "Skipped ID3 tag: %u bytes", (unsigned int)id3_skip);
                }
            }
            id3_processed = true;
        }
        
        // 尝试找到音频帧同步
        int sync_offset = -1;
        if (audio_format_ == AUDIO_FORMAT_MP3) {
            // MP3格式需要查找同步字
            sync_offset = MP3FindSyncWord(read_ptr, bytes_left);
        } else if (audio_format_ == AUDIO_FORMAT_M4A) {
            // M4A格式直接解码，不需要查找ADTS同步字
            // 腾讯音乐的M4A是MP4容器包装的raw AAC，没有ADTS头
            sync_offset = 0;  // 从当前位置开始
        } else {
            // 对于其他格式，暂时使用MP3的同步检测作为默认
            sync_offset = MP3FindSyncWord(read_ptr, bytes_left);
        }
        
        if (sync_offset < 0) {
            ESP_LOGW(TAG, "No audio sync word found, skipping %d bytes", bytes_left);
            bytes_left = 0;
            continue;
        }
        
        // 跳过到同步位置
        if (sync_offset > 0) {
            read_ptr += sync_offset;
            bytes_left -= sync_offset;
        }
        
        // 解码音频帧
        int16_t pcm_buffer[2304];
        int decode_result = -1;
        
        if (audio_format_ == AUDIO_FORMAT_MP3) {
            decode_result = MP3Decode(mp3_decoder_, &read_ptr, &bytes_left, pcm_buffer, 0);
        } else if (audio_format_ == AUDIO_FORMAT_M4A) {
            // M4A格式直接解码，不查找同步字
            decode_result = M4ADecode(m4a_decoder_, &read_ptr, &bytes_left, pcm_buffer, 0);
        } else {
            // 对于其他格式，暂时使用MP3解码作为默认
            decode_result = MP3Decode(mp3_decoder_, &read_ptr, &bytes_left, pcm_buffer, 0);
        }
        
        if (decode_result == 0) {
            // 解码成功，重置错误计数器
            // decode_error_count 在下面else分支中define，这里不需要重复定义
            
            // 获取帧信息
            if (audio_format_ == AUDIO_FORMAT_MP3) {
                MP3GetLastFrameInfo(mp3_decoder_, &mp3_frame_info_);
            } else if (audio_format_ == AUDIO_FORMAT_M4A) {
                // M4A格式获取帧信息
                M4AGetLastFrameInfo(m4a_decoder_, &m4a_frame_info_);
            } else {
                // 对于其他格式，暂时使用MP3帧信息作为默认
                MP3GetLastFrameInfo(mp3_decoder_, &mp3_frame_info_);
            }
            total_frames_decoded_++;
            
            // 基本的帧信息有效性检查，防止除零错误
            int sample_rate = 0;
            int channels = 0;
            int output_samples = 0;
            
            if (audio_format_ == AUDIO_FORMAT_MP3) {
                sample_rate = mp3_frame_info_.samprate;
                channels = mp3_frame_info_.nChans;
                output_samples = mp3_frame_info_.outputSamps;
            } else if (audio_format_ == AUDIO_FORMAT_M4A) {
                // M4A格式使用帧信息
                sample_rate = m4a_frame_info_.samprate;
                channels = m4a_frame_info_.nChans;
                output_samples = m4a_frame_info_.outputSamps;
            } else {
                // 对于其他格式，暂时使用MP3帧信息作为默认
                sample_rate = mp3_frame_info_.samprate;
                channels = mp3_frame_info_.nChans;
                output_samples = mp3_frame_info_.outputSamps;
            }
            
            if (sample_rate == 0 || channels == 0) {
                ESP_LOGW(TAG, "Invalid frame info: rate=%d, channels=%d, skipping", 
                        sample_rate, channels);
                continue;
            }
            
            // 计算当前帧的持续时间(毫秒)
            int frame_duration_ms = (output_samples * 1000) / (sample_rate * channels);
            
            // 更新当前播放时间
            current_play_time_ms_ += frame_duration_ms;
            
            ESP_LOGD(TAG, "Frame %d: time=%lldms, duration=%dms, rate=%d, ch=%d", 
                    total_frames_decoded_, current_play_time_ms_, frame_duration_ms,
                    sample_rate, channels);
            
            // 更新歌词显示 - 优化延迟补偿
            int buffer_latency_ms = 600; // 与test版本一致，保证同步稳定性
            UpdateLyricDisplay(current_play_time_ms_ + buffer_latency_ms);
            
            // 将PCM数据发送到Application的音频解码队列
            if (output_samples > 0) {
                int16_t* final_pcm_data = pcm_buffer;
                int final_sample_count = output_samples;
                
                // 如果是双通道，转换为单通道混合
                if (channels == 2) {
                    // 双通道转单通道：将左右声道混合
                    int stereo_samples = output_samples;  // 包含左右声道的总样本数
                    int mono_samples = stereo_samples / 2;  // 实际的单声道样本数
                    
                    // 使用预分配的数组而不是vector避免内存问题
                    static int16_t mono_buffer[2304];  // 最大支持1152*2的样本
                    
                    for (int i = 0; i < mono_samples; ++i) {
                        // 混合左右声道 (L + R) / 2
                        int left = pcm_buffer[i * 2];      // 左声道
                        int right = pcm_buffer[i * 2 + 1]; // 右声道
                        mono_buffer[i] = (int16_t)((left + right) / 2);
                    }
                    
                    final_pcm_data = mono_buffer;
                    final_sample_count = mono_samples;

                    ESP_LOGD(TAG, "Converted stereo to mono: %d -> %d samples", 
                            stereo_samples, mono_samples);
                } else if (channels == 1) {
                    // 已经是单声道，无需转换
                    ESP_LOGD(TAG, "Already mono audio: %d samples", final_sample_count);
                } else {
                    ESP_LOGW(TAG, "Unsupported channel count: %d, treating as mono", 
                            channels);
                }
                
                // 创建AudioStreamPacket
                AudioStreamPacket packet;
                packet.sample_rate = sample_rate;
                packet.frame_duration = 60;  // 使用Application默认的帧时长
                packet.timestamp = 0;
                
                // 将int16_t PCM数据转换为uint8_t字节数组
                size_t pcm_size_bytes = final_sample_count * sizeof(int16_t);
                packet.payload.resize(pcm_size_bytes);
                memcpy(packet.payload.data(), final_pcm_data, pcm_size_bytes);

                if (final_pcm_data_fft == nullptr) {
                    final_pcm_data_fft = (int16_t*)heap_caps_malloc(
                        final_sample_count * sizeof(int16_t),
                        MALLOC_CAP_SPIRAM
                    );
                }
                
                memcpy(
                    final_pcm_data_fft,
                    final_pcm_data,
                    final_sample_count * sizeof(int16_t)
                );
                
                ESP_LOGD(TAG, "Sending %d PCM samples (%d bytes, rate=%d, channels=%d->1) to Application", 
                        final_sample_count, pcm_size_bytes, sample_rate, channels);
                
                // 发送到Application的音频解码队列
                app.AddAudioData(std::move(packet));
                total_played += pcm_size_bytes;
                
                // 打印播放进度
                if (total_played % (128 * 1024) == 0) {
                    ESP_LOGI(TAG, "Played %d bytes, buffer size: %d", total_played, buffer_size_);
                }
            }
            
        } else {
            // 解码失败时减少日志频率，避免刷屏
            decode_error_count++;
            bool startup_resync_error = (total_played < (32 * 1024)) && (decode_result == -2 || decode_result == -8);

            if (!startup_resync_error && (decode_error_count <= 5 || decode_error_count % 100 == 0)) {
                ESP_LOGW(TAG, "Audio decode failed with error: %d (count: %d)", decode_result, decode_error_count);
            } else if (startup_resync_error && decode_error_count <= 5) {
                ESP_LOGD(TAG, "Startup decode resync, ignore error: %d (count: %d)", decode_result, decode_error_count);
            }
            
            // 跳过更多字节以加快同步，避免缓冲区快速消耗
            // MP3帧通常在144-2880字节之间，跳过128字节可以更快找到下一个有效帧
            int skip_bytes = std::min(1, bytes_left - 1);  // 与test版本一致，只跳过1字节
            if (skip_bytes > 0) {
                read_ptr += skip_bytes;
                bytes_left -= skip_bytes;
            } else if (bytes_left > 0) {
                read_ptr++;
                bytes_left--;
            } else {
                bytes_left = 0;
            }
        }
    }
    
    // 清理
    if (mp3_input_buffer) {
        heap_caps_free(mp3_input_buffer);
    }

    if (audio_format_ == AUDIO_FORMAT_OGG) {
        constexpr int kPlaybackDrainTimeoutMs = 4000;
        bool drained = audio_service.WaitForPlaybackDrain(kPlaybackDrainTimeoutMs);
        if (drained) {
            ESP_LOGI(TAG, "Playback queues drained before cleanup");
        } else {
            ESP_LOGW(TAG, "Timed out waiting %d ms for playback queue drain before cleanup",
                     kPlaybackDrainTimeoutMs);
        }
    }
    
    // 播放结束时进行基本清理，但不调用StopStreaming避免线程自我等待
    ESP_LOGI(TAG, "Audio stream playback finished, total played: %d bytes", total_played);
    ESP_LOGI(TAG, "Performing basic cleanup from play thread");
    
    // 停止播放标志
    is_playing_ = false;
    is_downloading_ = false;
    is_lyric_running_ = false;
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
    audio_service.ResetDecoder();
    ClearAudioBuffer();
    
    // 只在频谱显示模式下才停止FFT显示
    if (display_mode_ == DISPLAY_MODE_SPECTRUM) {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display) {
            display->stopFft();
            ESP_LOGI(TAG, "Stopped FFT display from play thread (spectrum mode)");
        }
    } else {
        ESP_LOGI(TAG, "Not in spectrum mode, skipping FFT stop");
    }
}

// 清空音频缓冲区
void Esp32Music::ClearAudioBuffer() {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    
    while (!audio_buffer_.empty()) {
        AudioChunk chunk = audio_buffer_.front();
        audio_buffer_.pop();
        if (chunk.data) {
            heap_caps_free(chunk.data);
        }
    }
    
    buffer_size_ = 0;
    ESP_LOGI(TAG, "Audio buffer cleared");
}

// 初始化MP3解码器
bool Esp32Music::InitializeMp3Decoder() {
    mp3_decoder_ = MP3InitDecoder();
    if (mp3_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize MP3 decoder");
        mp3_decoder_initialized_ = false;
        return false;
    }
    
    mp3_decoder_initialized_ = true;
    ESP_LOGI(TAG, "MP3 decoder initialized successfully");
    return true;
}

// 清理MP3解码器
void Esp32Music::CleanupMp3Decoder() {
    if (mp3_decoder_ != nullptr) {
        MP3FreeDecoder(mp3_decoder_);
        mp3_decoder_ = nullptr;
    }
    mp3_decoder_initialized_ = false;
    ESP_LOGI(TAG, "MP3 decoder cleaned up");
}

// 初始化M4A解码器
bool Esp32Music::InitializeM4ADecoder() {
    m4a_decoder_ = M4AAllocateDecoder();
    if (m4a_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize M4A decoder");
        m4a_decoder_initialized_ = false;
        return false;
    }
    
    m4a_decoder_initialized_ = true;
    ESP_LOGI(TAG, "M4A decoder initialized successfully");
    return true;
}

// 清理M4A解码器
void Esp32Music::CleanupM4ADecoder() {
    if (m4a_decoder_ != nullptr) {
        M4AFreeDecoder(m4a_decoder_);
        m4a_decoder_ = nullptr;
    }
    m4a_decoder_initialized_ = false;
    ESP_LOGI(TAG, "M4A decoder cleaned up");
}

// 重置采样率到原始值
void Esp32Music::ResetSampleRate() {
    auto& board = Board::GetInstance();
    auto codec = board.GetAudioCodec();
    if (codec && codec->original_output_sample_rate() > 0 && 
        codec->output_sample_rate() != codec->original_output_sample_rate()) {
        ESP_LOGI(TAG, "重置采样率：从 %d Hz 重置到原始值 %d Hz", 
                codec->output_sample_rate(), codec->original_output_sample_rate());
        if (codec->SetOutputSampleRate(-1)) {  // -1 表示重置到原始值
            ESP_LOGI(TAG, "成功重置采样率到原始值: %d Hz", codec->output_sample_rate());
        } else {
            ESP_LOGW(TAG, "无法重置采样率到原始值");
        }
    }
}

// 跳过MP3文件开头的ID3标签
size_t Esp32Music::SkipId3Tag(uint8_t* data, size_t size) {
    if (!data || size < 10) {
        return 0;
    }
    
    // 检查ID3v2标签头 "ID3"
    if (memcmp(data, "ID3", 3) != 0) {
        return 0;
    }
    
    // 计算标签大小（synchsafe integer格式）
    uint32_t tag_size = ((uint32_t)(data[6] & 0x7F) << 21) |
                        ((uint32_t)(data[7] & 0x7F) << 14) |
                        ((uint32_t)(data[8] & 0x7F) << 7)  |
                        ((uint32_t)(data[9] & 0x7F));
    
    // ID3v2头部(10字节) + 标签内容
    size_t total_skip = 10 + tag_size;
    
    // 确保不超过可用数据大小
    if (total_skip > size) {
        total_skip = size;
    }
    
    ESP_LOGI(TAG, "Found ID3v2 tag, skipping %u bytes", (unsigned int)total_skip);
    return total_skip;
}

// 下载歌词
bool Esp32Music::DownloadLyrics(const std::string& lyric_url) {
    ESP_LOGI(TAG, "Downloading lyrics from: %s", lyric_url.c_str());
    
    // 检查URL是否为空
    if (lyric_url.empty()) {
        ESP_LOGE(TAG, "Lyric URL is empty!");
        return false;
    }
    
    // 添加重试逻辑
    const int max_retries = 3;
    int retry_count = 0;
    bool success = false;
    std::string lyric_content;
    std::string current_url = lyric_url;
    int redirect_count = 0;
    const int max_redirects = 5;  // 最多允许5次重定向
    
    while (retry_count < max_retries && !success && redirect_count < max_redirects) {
        if (retry_count > 0) {
            ESP_LOGI(TAG, "Retrying lyric download (attempt %d of %d)", retry_count + 1, max_retries);
            // 重试前暂停一下
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        
        // 使用Board提供的HTTP客户端
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        if (!http) {
            ESP_LOGE(TAG, "Failed to create HTTP client for lyric download");
            retry_count++;
            continue;
        }
        
        // 设置基本请求头
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "text/plain");
        
        // 打开GET连接
        ESP_LOGI(TAG, "小智开源音乐固件qq交流群:1074768087");
        if (!http->Open("GET", current_url)) {
            ESP_LOGE(TAG, "Failed to open HTTP connection for lyrics");
            // 移除delete http; 因为unique_ptr会自动管理内存
            retry_count++;
            continue;
        }
        
        // 检查HTTP状态码
        int status_code = http->GetStatusCode();
        ESP_LOGI(TAG, "Lyric download HTTP status code: %d", status_code);
        
        // 处理重定向
        while ((status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 || status_code == 308) 
               && redirect_count < max_redirects) {
            // 获取重定向URL
            std::string redirect_url = http->GetResponseHeader("Location");
            if (redirect_url.empty()) {
                ESP_LOGE(TAG, "Redirect response missing Location header");
                http->Close();
                retry_count++;
                break;
            }
            
            // 更新当前URL
            current_url = redirect_url;
            redirect_count++;
            
            ESP_LOGI(TAG, "Following redirect #%d to: %s", redirect_count, current_url.c_str());
            
            // 关闭当前连接并打开新连接
            http->Close();
            if (!http->Open("GET", current_url)) {
                ESP_LOGE(TAG, "Failed to connect to redirected URL: %s", current_url.c_str());
                retry_count++;
                break;
            }
            
            status_code = http->GetStatusCode();
        }
        
        if (redirect_count >= max_redirects) {
            ESP_LOGE(TAG, "Too many redirects (>%d), giving up", max_redirects);
            http->Close();
            retry_count++;
            continue;
        }
        
        // 处理重定向后的状态码
        if (status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 || status_code == 308) {
            // 由于无法获取Location头，只能报告重定向但无法继续
            ESP_LOGW(TAG, "Received redirect status %d but cannot follow redirect (no Location header)", status_code);
            http->Close();
            retry_count++;
            continue;
        }
        
        // 非200系列状态码视为错误
        if (status_code < 200 || status_code >= 300) {
            ESP_LOGE(TAG, "HTTP GET failed with status code: %d", status_code);
            http->Close();
            retry_count++;
            continue;
        }
        
        // 读取响应
        lyric_content.clear();
        char buffer[1024];
        int bytes_read;
        bool read_error = false;
        int total_read = 0;
        
        // 由于无法获取Content-Length和Content-Type头，我们不知道预期大小和内容类型
        ESP_LOGD(TAG, "Starting to read lyric content");
        
        while (true) {
            bytes_read = http->Read(buffer, sizeof(buffer) - 1);
            // ESP_LOGD(TAG, "Lyric HTTP read returned %d bytes", bytes_read); // 注释掉以减少日志输出
            
            if (bytes_read > 0) {
                buffer[bytes_read] = '\0';
                lyric_content += buffer;
                total_read += bytes_read;
                
                // 定期打印下载进度 - 改为DEBUG级别减少输出
                if (total_read % 4096 == 0) {
                    ESP_LOGD(TAG, "Downloaded %d bytes so far", total_read);
                }
            } else if (bytes_read == 0) {
                // 正常结束，没有更多数据
                ESP_LOGD(TAG, "Lyric download completed, total bytes: %d", total_read);
                success = true;
                break;
            } else {
                // bytes_read < 0，可能是ESP-IDF的已知问题
                // 如果已经读取到了一些数据，则认为下载成功
                if (!lyric_content.empty()) {
                    ESP_LOGW(TAG, "HTTP read returned %d, but we have data (%d bytes), continuing", bytes_read, lyric_content.length());
                    success = true;
                    break;
                } else {
                    ESP_LOGE(TAG, "Failed to read lyric data: error code %d", bytes_read);
                    read_error = true;
                    break;
                }
            }
        }
        
        http->Close();
        
        if (read_error) {
            retry_count++;
            continue;
        }
        
        // 如果成功读取数据，跳出重试循环
        if (success) {
            break;
        }
    }
    
    // 检查是否超过了最大重试次数
    if (retry_count >= max_retries) {
        ESP_LOGE(TAG, "Failed to download lyrics after %d attempts", max_retries);
        return false;
    }
    
    // 记录前几个字节的数据，帮助调试
    if (!lyric_content.empty()) {
        size_t preview_size = std::min(lyric_content.size(), size_t(500));
        std::string preview = lyric_content.substr(0, preview_size);
        ESP_LOGI(TAG, "Lyric content preview (%d bytes total):", lyric_content.length());
        ESP_LOGI(TAG, "%s", preview.c_str());
        
        // 检查是否是JSON格式（可能API返回的是JSON包装的歌词）
        if (lyric_content[0] == '{') {
            ESP_LOGI(TAG, "Lyric content appears to be JSON, attempting to extract LRC");
            
            // 尝试解析JSON
            cJSON* json = cJSON_Parse(lyric_content.c_str());
            if (json) {
                // 先尝试获取 data 对象
                cJSON* data_obj = cJSON_GetObjectItem(json, "data");
                if (cJSON_IsObject(data_obj)) {
                    // 从 data 对象中获取 lyric 字段
                    cJSON* lyric_field = cJSON_GetObjectItem(data_obj, "lyric");
                    if (cJSON_IsString(lyric_field) && lyric_field->valuestring) {
                        std::string extracted_lrc = lyric_field->valuestring;
                        ESP_LOGI(TAG, "Extracted LRC from data.lyric (%d bytes)", extracted_lrc.length());
                        cJSON_Delete(json);
                        return ParseLyrics(extracted_lrc);  // 递归解析提取的LRC
                    }
                }
                
                // 如果没有data对象，尝试直接获取字段
                cJSON* lrc_field = cJSON_GetObjectItem(json, "lrc");
                if (!lrc_field) {
                    lrc_field = cJSON_GetObjectItem(json, "lyric");
                }
                
                if (cJSON_IsString(lrc_field) && lrc_field->valuestring) {
                    std::string extracted_lrc = lrc_field->valuestring;
                    ESP_LOGI(TAG, "Extracted LRC from JSON (%d bytes)", extracted_lrc.length());
                    cJSON_Delete(json);
                    return ParseLyrics(extracted_lrc);  // 递归解析提取的LRC
                }
                cJSON_Delete(json);
            }
            ESP_LOGW(TAG, "Failed to extract LRC from JSON format");
            return false;
        }
    } else {
        ESP_LOGE(TAG, "Failed to download lyrics or lyrics are empty");
        return false;
    }
    
    ESP_LOGI(TAG, "Lyrics downloaded successfully, size: %d bytes", lyric_content.length());
    return ParseLyrics(lyric_content);
}

// 解析歌词
bool Esp32Music::ParseLyrics(const std::string& lyric_content) {
    ESP_LOGI(TAG, "Parsing lyrics content");
    
    // 打印前100字节的歌词内容用于调试
    if (!lyric_content.empty()) {
        size_t preview_size = std::min(lyric_content.size(), size_t(200));
        std::string preview = lyric_content.substr(0, preview_size);
        ESP_LOGI(TAG, "Lyric preview: %s", preview.c_str());
    }
    
    // 使用锁保护lyrics_数组访问
    std::lock_guard<std::mutex> lock(lyrics_mutex_);
    
    lyrics_.clear();
    
    // 处理可能包含\n转义字符的字符串
    std::string processed_content = lyric_content;
    
    // 将\n替换为真正的换行符
    size_t pos = 0;
    while ((pos = processed_content.find("\\n", pos)) != std::string::npos) {
        processed_content.replace(pos, 2, "\n");
        pos += 1;
    }
    
    // 按行分割歌词内容
    std::istringstream stream(processed_content);
    std::string line;
    int line_count = 0;
    int parsed_count = 0;
    
    while (std::getline(stream, line)) {
        line_count++;
        
        // 去除行尾的回车符
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        
        // 跳过空行
        if (line.empty()) {
            continue;
        }
        
        // 解析LRC格式: [mm:ss.xx]歌词文本
        if (line.length() > 10 && line[0] == '[') {
            size_t close_bracket = line.find(']');
            if (close_bracket != std::string::npos) {
                std::string tag_or_time = line.substr(1, close_bracket - 1);
                std::string content = line.substr(close_bracket + 1);
                
                // 检查是否包含冒号
                size_t colon_pos = tag_or_time.find(':');
                if (colon_pos != std::string::npos) {
                    std::string left_part = tag_or_time.substr(0, colon_pos);
                    
                    // 检查冒号左边是否全是数字（分钟）
                    bool is_time_format = !left_part.empty();
                    for (char c : left_part) {
                        if (!isdigit(c)) {
                            is_time_format = false;
                            break;
                        }
                    }
                    
                    // 如果不是时间格式，跳过这一行（元数据标签）
                    if (!is_time_format) {
                        ESP_LOGD(TAG, "Skipping metadata tag: [%s]", tag_or_time.c_str());
                        continue;
                    }
                    
                    // 是时间格式，解析时间戳
                    try {
                        int minutes = std::stoi(left_part);
                        std::string right_part = tag_or_time.substr(colon_pos + 1);
                        float seconds = std::stof(right_part);
                        int timestamp_ms = minutes * 60 * 1000 + (int)(seconds * 1000);
                        
                        // 处理歌词文本
                        std::string safe_lyric_text = content;
                        
                        lyrics_.push_back(std::make_pair(timestamp_ms, safe_lyric_text));
                        parsed_count++;
                        
                        if (parsed_count <= 3) {  // 只打印前3行
                            ESP_LOGD(TAG, "[%02d:%05.2f] %s", minutes, seconds, 
                                    safe_lyric_text.empty() ? "(empty)" : safe_lyric_text.c_str());
                        }
                    } catch (const std::exception& e) {
                        ESP_LOGW(TAG, "Failed to parse time on line %d: [%s] - %s", 
                                line_count, tag_or_time.c_str(), e.what());
                    }
                } else {
                    ESP_LOGD(TAG, "Line %d: No colon in tag: [%s]", line_count, tag_or_time.c_str());
                }
            } else {
                ESP_LOGD(TAG, "Line %d: No closing bracket", line_count);
            }
        } else {
            ESP_LOGD(TAG, "Line %d: Not LRC format: %s", line_count, 
                    line.length() > 50 ? line.substr(0, 50).c_str() : line.c_str());
        }
    }
    
    // 按时间戳排序
    std::sort(lyrics_.begin(), lyrics_.end());
    
    ESP_LOGI(TAG, "Parsed %d lyric lines from %d total lines", lyrics_.size(), line_count);
    return !lyrics_.empty();
}

// 歌词显示线程
void Esp32Music::LyricDisplayThread() {
    ESP_LOGI(TAG, "Lyric display thread started");
    
    if (!DownloadLyrics(current_lyric_url_)) {
        ESP_LOGE(TAG, "Failed to download or parse lyrics");
        is_lyric_running_ = false;
        return;
    }
    
    // 定期检查是否需要更新显示(频率可以降低)
    while (is_lyric_running_ && is_playing_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    
    ESP_LOGI(TAG, "Lyric display thread finished");
}

void Esp32Music::UpdateLyricDisplay(int64_t current_time_ms) {
    // Never render lyric lines while radio stream is active.
    if (is_radio_stream_.load()) {
        return;
    }

    std::lock_guard<std::mutex> lock(lyrics_mutex_);
    
    if (lyrics_.empty()) {
        return;
    }
    
    // 查找当前应该显示的歌词索引
    int new_lyric_index = -1;
    int start_index = (current_lyric_index_.load() >= 0) ? current_lyric_index_.load() : 0;
    
    // 正向查找:找到最后一个时间戳小于等于当前时间的歌词
    for (int i = start_index; i < (int)lyrics_.size(); i++) {
        if (lyrics_[i].first <= current_time_ms) {
            new_lyric_index = i;
        } else {
            break;
        }
    }
    
    // 如果没找到,可能时间倒退了,从头开始查找
    if (new_lyric_index == -1 && start_index > 0) {
        for (int i = 0; i < start_index; i++) {
            if (lyrics_[i].first <= current_time_ms) {
                new_lyric_index = i;
            } else {
                break;
            }
        }
    }
    
    // 歌词索引发生变化时更新显示
    if (new_lyric_index != current_lyric_index_) {
        current_lyric_index_ = new_lyric_index;
        
        std::string lyric_text;
        int lyric_timestamp = 0;
        
        if (current_lyric_index_ >= 0 && current_lyric_index_ < (int)lyrics_.size()) {
            lyric_text = lyrics_[current_lyric_index_].second;
            lyric_timestamp = lyrics_[current_lyric_index_].first;
        }
        
        // 更新屏幕显示
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display) {
            display->SetChatMessage("lyric", lyric_text.c_str());
        }
        
        // 【音画同步】串口输出歌词,带时间戳和进度信息
        if (!lyric_text.empty()) {
            // 计算时间格式 [mm:ss.xx]
            int minutes = lyric_timestamp / 60000;
            int seconds = (lyric_timestamp % 60000) / 1000;
            int centiseconds = (lyric_timestamp % 1000) / 10;
            
            int cur_minutes = current_time_ms / 60000;
            int cur_seconds = (current_time_ms % 60000) / 1000;
            
            // 计算歌词进度
            int total_lyrics = lyrics_.size();
            int progress_percent = (current_lyric_index_ + 1) * 100 / total_lyrics;
            
            // 生成进度条 [####------] 10字符
            char progress_bar[12];
            int bar_filled = progress_percent / 10;
            for (int i = 0; i < 10; i++) {
                progress_bar[i] = (i < bar_filled) ? '#' : '-';
            }
            progress_bar[10] = '\0';
            
            // 串口输出格式化歌词信息
            ESP_LOGI(TAG, "\n");
            ESP_LOGI(TAG, "╔════════════════════════════════════════╗");
            ESP_LOGI(TAG, "║ 歌词:[%02d:%02d.%02d] %s", 
                    minutes, seconds, centiseconds, lyric_text.c_str());
            ESP_LOGI(TAG, "║ 当前: %02d:%02d | 进度: [%s] %d%%",
                    cur_minutes, cur_seconds, progress_bar, progress_percent);
            ESP_LOGI(TAG, "║ 行数: %d/%d", 
                    current_lyric_index_ + 1, total_lyrics);
            ESP_LOGI(TAG, "╚════════════════════════════════════════╝");
            ESP_LOGI(TAG, "\n");
        }
        
        ESP_LOGD(TAG, "Lyric synced at %lldms: %s", 
                current_time_ms, 
                lyric_text.empty() ? "(silent)" : lyric_text.c_str());
    }
}

// 删除复杂的认证初始化方法，使用简单的静态函数

// 删除复杂的类方法，使用简单的静态函数

/**
 * @brief 添加认证头到HTTP请求
 * @param http_client HTTP客户端指针
 * 
 * 添加的认证头包括：
 * - X-MAC-Address: 设备MAC地址
 * - X-Chip-ID: 设备芯片ID
 * - X-Timestamp: 当前时间戳
 * - X-Dynamic-Key: 动态生成的密钥
 */
// 删除复杂的AddAuthHeaders方法，使用简单的静态函数

// 删除复杂的认证验证和配置方法，使用简单的静态函数

// 显示模式控制方法实现
void Esp32Music::SetDisplayMode(DisplayMode mode) {
    DisplayMode old_mode = display_mode_.load();
    display_mode_ = mode;
    
    ESP_LOGI(TAG, "Display mode changed from %s to %s", 
            (old_mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS",
            (mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS");
}

void Esp32Music::SetAudioSource(AudioSource source) {
    AudioSource old_source = audio_source_.load();
    audio_source_ = source;

    ESP_LOGI(TAG, "Audio source changed from %s to %s",
             old_source == AUDIO_SOURCE_STREAM ? "STREAM_OPUS" : "NETEASE_MP3",
             source == AUDIO_SOURCE_STREAM ? "STREAM_OPUS" : "NETEASE_MP3");
}

void Esp32Music::SetNowPlayingTitle(const std::string& title, bool is_radio) {
    current_song_name_ = title;
    is_radio_stream_ = is_radio;
    song_name_displayed_ = false;

    // Radio mode should not keep stale lyric text on the UI.
    if (is_radio) {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display) {
            display->SetChatMessage("lyric", "");
        }
    }
}

void Esp32Music::StartStreamingMusic(const std::string& song_name) {
    ESP_LOGI(TAG, "Starting to stream music: %s", song_name.c_str());
    
    // 保存当前的音频服务状态
    auto& app = Application::GetInstance();
    auto& audio_service = app.GetAudioService();
    
    // 临时禁用语音处理和唤醒词检测，避免与AFE冲突
    ESP_LOGI(TAG, "Disabling voice processing and wake word detection for music playback");
    audio_service.EnableVoiceProcessing(false);
    audio_service.EnableWakeWordDetection(false);
    
    // 设置歌曲名
    SetNowPlayingTitle(song_name, false);
    
    // 启动下载和播放线程
    is_playing_ = true;
    is_downloading_ = true;
    
    // 创建下载线程
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.thread_name = "music_download";
    cfg.stack_size = 8192;
    cfg.pin_to_core = 1;  // 绑定到核心1
    esp_pthread_set_cfg(&cfg);
    
    xTaskCreate([](void* arg) {
        Esp32Music* music = (Esp32Music*)arg;
        music->DownloadAudioStream();
        vTaskDelete(NULL);
    }, "music_download", 8192, this, 5, NULL);
    
    // 创建播放线程
    cfg = esp_pthread_get_default_config();
    cfg.thread_name = "music_play";
    cfg.stack_size = 8192;
    cfg.pin_to_core = 0;  // 绑定到核心0
    esp_pthread_set_cfg(&cfg);
    
    xTaskCreate([](void* arg) {
        Esp32Music* music = (Esp32Music*)arg;
        music->PlayAudioStream();
        vTaskDelete(NULL);
    }, "music_play", 8192, this, 5, NULL);
}

void Esp32Music::StopMusicStreaming() {
    ESP_LOGI(TAG, "Stopping music streaming - current state: downloading=%d, playing=%d", 
             is_downloading_.load(), is_playing_.load());
    
    // 停止下载和播放
    is_downloading_ = false;
    is_playing_ = false;
    
    // 通知Application音乐播放已停止
    auto& app = Application::GetInstance();
    app.NotifyMusicPlaybackStopped();
    
    // 重置采样率到原始值
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec && codec->output_enabled()) {
        ESP_LOGI(TAG, "重置采样率：从 %d Hz 重置到原始值 %d Hz", 
                codec->output_sample_rate(), original_sample_rate_);
        if (codec->SetOutputSampleRate(original_sample_rate_)) {
            ESP_LOGI(TAG, "成功重置采样率到原始值: %d Hz", original_sample_rate_);
        }
    }
    
    // 清理缓冲区
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        while (!audio_buffer_.empty()) {
            AudioChunk chunk = audio_buffer_.front();
            audio_buffer_.pop();
            heap_caps_free(chunk.data);
        }
        buffer_size_ = 0;
        buffer_cv_.notify_all();
    }
    
    ESP_LOGI(TAG, "Music streaming stopped and audio service restored");
}
