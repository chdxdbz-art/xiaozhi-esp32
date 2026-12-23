#include "music_player.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "sd_novel_manager.h"
#include "settings.h"

#include "esp_mp3_dec.h"
#include <cJSON.h>
#include <dirent.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

static const char* TAG = "MusicPlayer";
static const char* DEFAULT_MUSIC_API = "https://api.vkeys.cn/v2/music/netease?word=%s&choose=1&quality=4";

namespace {

// 128KB PSRAM 环形缓冲区：把网络下载和音频解码彻底解耦，消除卡顿
struct PsramRingBuffer {
    uint8_t* data = nullptr;
    size_t capacity = 128 * 1024;
    size_t head = 0;
    size_t tail = 0;
    size_t size = 0;
    bool eof = false;
    std::mutex mtx;

    bool Init() {
        data = static_cast<uint8_t*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!data) {
            capacity = 32 * 1024;
            data = static_cast<uint8_t*>(malloc(capacity));
        }
        return data != nullptr;
    }

    void Free() {
        if (data) {
            heap_caps_free(data);
            data = nullptr;
        }
    }

    size_t Available() {
        std::lock_guard<std::mutex> lock(mtx);
        return size;
    }

    size_t FreeSpace() {
        std::lock_guard<std::mutex> lock(mtx);
        return capacity - size;
    }

    void SetEof() {
        std::lock_guard<std::mutex> lock(mtx);
        eof = true;
    }

    bool IsEof() {
        std::lock_guard<std::mutex> lock(mtx);
        return eof;
    }

    size_t Write(const uint8_t* src, size_t len) {
        std::lock_guard<std::mutex> lock(mtx);
        size_t to_write = std::min(len, capacity - size);
        size_t first = std::min(to_write, capacity - tail);
        if (first > 0) std::memcpy(data + tail, src, first);
        size_t second = to_write - first;
        if (second > 0) std::memcpy(data, src + first, second);
        tail = (tail + to_write) % capacity;
        size += to_write;
        return to_write;
    }

    size_t Read(uint8_t* dst, size_t max_len) {
        std::lock_guard<std::mutex> lock(mtx);
        size_t to_read = std::min(max_len, size);
        size_t first = std::min(to_read, capacity - head);
        if (first > 0) std::memcpy(dst, data + head, first);
        size_t second = to_read - first;
        if (second > 0) std::memcpy(dst + first, data, second);
        head = (head + to_read) % capacity;
        size -= to_read;
        return to_read;
    }
};

struct DownloadTaskArgs {
    PsramRingBuffer* rb;
    std::atomic<bool>* stop_flag;
    std::atomic<bool>* done_flag;
    bool is_local;
    std::string target;
};

void DownloadTaskEntry(void* arg) {
    auto* args = static_cast<DownloadTaskArgs*>(arg);
    std::vector<uint8_t> tmp(4096);

    if (args->is_local) {
        FILE* fp = fopen(args->target.c_str(), "rb");
        if (fp) {
            while (!args->stop_flag->load()) {
                size_t free_sp = args->rb->FreeSpace();
                if (free_sp < 1024) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                size_t to_read = std::min(tmp.size(), free_sp);
                size_t got = fread(tmp.data(), 1, to_read, fp);
                if (got == 0) break;
                args->rb->Write(tmp.data(), got);
            }
            fclose(fp);
        }
    } else {
        auto network = Board::GetInstance().GetNetwork();
        auto http = network ? network->CreateHttp(4) : nullptr;
        if (http) {
            http->SetTimeout(15000);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            auto opened = http->Open("GET", args->target);
            auto status = opened ? http->GetStatusCode() : std::unexpected(opened.error());
            if (status && (*status == 200 || *status == 206)) {
                while (!args->stop_flag->load()) {
                    size_t free_sp = args->rb->FreeSpace();
                    if (free_sp < 2048) {
                        vTaskDelay(pdMS_TO_TICKS(10));
                        continue;
                    }
                    size_t to_read = std::min(tmp.size(), free_sp);
                    auto ret = http->Read(reinterpret_cast<char*>(tmp.data()), to_read);
                    if (!ret || *ret <= 0) break;
                    args->rb->Write(tmp.data(), static_cast<size_t>(*ret));
                }
            } else {
                ESP_LOGE(TAG, "Download task failed to open stream: %s", args->target.c_str());
            }
            http->Close();
        }
    }

    args->rb->SetEof();
    args->done_flag->store(true);
    delete args;
    vTaskDelete(nullptr);
}

std::string UrlEncode(const std::string& value) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

}  // namespace

std::string MusicPlayer::GetApiUrl() {
    Settings settings("music", false);
    std::string url = settings.GetString("api_url");
    return url.empty() ? std::string(DEFAULT_MUSIC_API) : url;
}

void MusicPlayer::SetApiUrl(const std::string& url) {
    Settings settings("music", true);
    if (url.empty()) {
        settings.EraseKey("api_url");
    } else {
        settings.SetString("api_url", url);
    }
}

void MusicPlayer::Stop() {
    stop_requested_.store(true);
    for (int i = 0; i < 60 && playing_.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

std::string MusicPlayer::ListLocalSongs() {
    if (!SdNovelManager::GetInstance().InitSdCard()) {
        return "未检测到 SD 卡，请先插好 SD 卡。";
    }
    DIR* dir = opendir("/sdcard");
    if (!dir) return "无法打开 SD 卡目录。";

    std::string list;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (name.size() > 4) {
            std::string ext = name.substr(name.size() - 4);
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".mp3") {
                if (!list.empty()) list += "、";
                list += name;
            }
        }
    }
    closedir(dir);
    return list.empty() ? "SD 卡里还没有 MP3 歌曲，可通过局域网网页上传。" : ("SD 卡里的歌曲有：" + list);
}

std::string MusicPlayer::PlayLocal(const std::string& filename) {
    if (!SdNovelManager::GetInstance().InitSdCard()) {
        return "未检测到 SD 卡，无法播放本地歌曲。";
    }
    std::string path = "/sdcard/" + filename;
    FILE* test_fp = fopen(path.c_str(), "rb");
    if (!test_fp) {
        return "在 SD 卡里找不到文件：" + filename;
    }
    fclose(test_fp);

    Stop();
    stop_requested_.store(false);
    playing_.store(true);

    auto* params = new PlayTaskParams{true, path, filename};
    if (xTaskCreate(PlayTaskEntry, "music_play", 8192, params, 5, &task_handle_) != pdPASS) {
        delete params;
        playing_.store(false);
        return "启动本地播放器失败（内存不足）。";
    }
    return "好的，马上播放本地歌曲：" + filename;
}

std::string MusicPlayer::PlayOnline(const std::string& song_name, const std::string& artist) {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return "当前网络不可用，无法在线搜歌。";
    }

    std::string keyword = artist.empty() ? song_name : (song_name + " " + artist);
    std::string api_tpl = GetApiUrl();
    std::string req_url = api_tpl;
    size_t pos = req_url.find("%s");
    if (pos != std::string::npos) {
        req_url.replace(pos, 2, UrlEncode(keyword));
    } else {
        req_url += UrlEncode(keyword);
    }

    ESP_LOGI(TAG, "Searching music: %s", req_url.c_str());
    http->SetTimeout(10000);
    http->SetHeader("User-Agent", "Mozilla/5.0");
    if (auto opened = http->Open("GET", req_url); !opened) {
        return "连接音乐接口失败，可在局域网网页更换音乐源地址。";
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        http->Close();
        return "音乐接口返回异常，请稍后再试或更换音乐源。";
    }

    std::string body = http->ReadAll();
    http->Close();

    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) {
        return "音乐接口返回格式无法解析。";
    }

    std::string mp3_url;
    std::string title = song_name;

    auto extract_str = [](cJSON* obj, const char* key) -> std::string {
        if (!obj) return "";
        cJSON* item = cJSON_GetObjectItem(obj, key);
        return (cJSON_IsString(item) && item->valuestring) ? std::string(item->valuestring) : "";
    };

    cJSON* data = cJSON_GetObjectItem(root, "data");
    if (cJSON_IsArray(data) && cJSON_GetArraySize(data) > 0) {
        data = cJSON_GetArrayItem(data, 0);
    }

    mp3_url = extract_str(data, "url");
    if (mp3_url.empty()) mp3_url = extract_str(data, "audio_url");
    if (mp3_url.empty()) mp3_url = extract_str(root, "url");
    if (mp3_url.empty()) mp3_url = extract_str(root, "audio_url");

    std::string api_title = extract_str(data, "song");
    if (api_title.empty()) api_title = extract_str(data, "name");
    if (api_title.empty()) api_title = extract_str(data, "title");
    std::string api_singer = extract_str(data, "singer");
    if (api_singer.empty()) api_singer = extract_str(data, "artist");
    if (!api_title.empty()) {
        title = api_singer.empty() ? api_title : (api_title + " - " + api_singer);
    }

    cJSON_Delete(root);

    if (mp3_url.empty()) {
        return "未找到《" + song_name + "》的免费播放链接（可能是 VIP 版权受限，可传 MP3 到 SD 卡播放）。";
    }

    Stop();
    stop_requested_.store(false);
    playing_.store(true);

    auto* params = new PlayTaskParams{false, mp3_url, title};
    if (xTaskCreate(PlayTaskEntry, "music_play", 8192, params, 5, &task_handle_) != pdPASS) {
        delete params;
        playing_.store(false);
        return "启动音乐播放任务失败。";
    }
    return "好的，即将为您播放：" + title;
}

void MusicPlayer::PlayTaskEntry(void* arg) {
    auto* params = static_cast<PlayTaskParams*>(arg);
    MusicPlayer::GetInstance().RunPlayback(*params);
    delete params;
    MusicPlayer::GetInstance().task_handle_ = nullptr;
    MusicPlayer::GetInstance().playing_.store(false);
    vTaskDelete(nullptr);
}

void MusicPlayer::RunPlayback(const PlayTaskParams& params) {
    // 稍等云端切到 Speaking 说完“即将为您播放”
    vTaskDelay(pdMS_TO_TICKS(800));
    for (int i = 0; i < 60 && !stop_requested_.load(); ++i) {
        auto state = Application::GetInstance().GetDeviceState();
        if (state == kDeviceStateIdle || state == kDeviceStateListening) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (stop_requested_.load()) return;

    // 关键：播放期间切到高性能模式，关闭 Wi-Fi 省电休眠，消除网络抖动
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    std::string ui_msg = "♪ 正在播放：" + params.title;
    Application::GetInstance().Schedule([ui_msg]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) display->SetChatMessage("assistant", ui_msg.c_str());
    });

    StreamAndDecode(params.is_local, params.target, params.title);

    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    Application::GetInstance().Schedule([]() {
        auto display = Board::GetInstance().GetDisplay();
        if (display) display->SetChatMessage("assistant", "");
    });
}

void MusicPlayer::StreamAndDecode(bool is_local, const std::string& target, const std::string& title) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return;

    PsramRingBuffer rb;
    if (!rb.Init()) {
        ESP_LOGE(TAG, "Failed to allocate ring buffer");
        return;
    }

    void* dec_handle = nullptr;
    if (esp_mp3_dec_open(nullptr, 0, &dec_handle) != ESP_AUDIO_ERR_OK || !dec_handle) {
        ESP_LOGE(TAG, "Failed to open MP3 decoder");
        rb.Free();
        return;
    }

    // 启动后台下载线程（与解码线程分离）
    std::atomic<bool> dl_stop{false};
    std::atomic<bool> dl_done{false};
    auto* dl_args = new DownloadTaskArgs{&rb, &dl_stop, &dl_done, is_local, target};
    if (xTaskCreate(DownloadTaskEntry, "music_dl", 6144, dl_args, 4, nullptr) != pdPASS) {
        delete dl_args;
        esp_mp3_dec_close(dec_handle);
        rb.Free();
        return;
    }

    // 预缓冲 16KB（约 1 秒音频）再开唱，彻底避免开头卡顿
    for (int i = 0; i < 300 && !stop_requested_.load(); ++i) {
        if (rb.Available() >= 16384 || rb.IsEof()) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    codec->EnableOutput(true);
    const int dst_rate = codec->output_sample_rate() > 0 ? codec->output_sample_rate() : 24000;
    const int dst_ch = codec->output_channels() > 0 ? codec->output_channels() : 1;

    std::vector<uint8_t> in_buf(4096);
    std::vector<uint8_t> out_buf(8192);
    std::vector<int16_t> mono_pcm;
    std::vector<int16_t> resampled_pcm;

    size_t buf_len = 0;
    bool need_more_data = false;
    esp_audio_dec_info_t dec_info = {};

    while (!stop_requested_.load()) {
        bool eof = rb.IsEof();
        if ((need_more_data || buf_len < in_buf.size() / 2) && buf_len < in_buf.size()) {
            size_t got = rb.Read(in_buf.data() + buf_len, in_buf.size() - buf_len);
            if (got > 0) {
                buf_len += got;
                need_more_data = false;
            } else if (!eof) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }

        if (buf_len == 0 && rb.IsEof()) break;

        esp_audio_dec_in_raw_t raw = {};
        raw.buffer = in_buf.data();
        raw.len = static_cast<uint32_t>(buf_len);

        esp_audio_dec_out_frame_t out_frame = {};
        out_frame.buffer = out_buf.data();
        out_frame.len = static_cast<uint32_t>(out_buf.size());

        esp_audio_err_t ret = esp_mp3_dec_decode(dec_handle, &raw, &out_frame, &dec_info);
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out_frame.needed_size > out_buf.size()) {
            out_buf.resize(out_frame.needed_size);
            continue;
        }

        size_t consumed = raw.consumed;
        if (consumed == 0) {
            if (ret == ESP_AUDIO_ERR_DATA_LACK && !rb.IsEof() && buf_len < in_buf.size()) {
                need_more_data = true;
                continue;
            }
            consumed = 1;
        }
        if (consumed < buf_len) {
            std::memmove(in_buf.data(), in_buf.data() + consumed, buf_len - consumed);
            buf_len -= consumed;
        } else {
            buf_len = 0;
        }

        if (ret != ESP_AUDIO_ERR_OK || out_frame.decoded_size == 0) {
            if (rb.IsEof() && buf_len == 0) break;
            continue;
        }

        const int src_rate = dec_info.sample_rate > 0 ? static_cast<int>(dec_info.sample_rate) : 44100;
        const int src_ch = dec_info.channel > 0 ? static_cast<int>(dec_info.channel) : 2;
        const int16_t* pcm_in = reinterpret_cast<const int16_t*>(out_buf.data());
        const size_t total_samples = out_frame.decoded_size / sizeof(int16_t);
        const size_t src_frames = total_samples / src_ch;
        if (src_frames == 0) continue;

        mono_pcm.resize(src_frames);
        if (src_ch == 2) {
            for (size_t i = 0; i < src_frames; ++i) {
                mono_pcm[i] = static_cast<int16_t>((static_cast<int32_t>(pcm_in[2 * i]) + pcm_in[2 * i + 1]) / 2);
            }
        } else {
            std::memcpy(mono_pcm.data(), pcm_in, src_frames * sizeof(int16_t));
        }

        const size_t dst_frames = std::max<size_t>(1, (src_frames * dst_rate) / src_rate);
        resampled_pcm.resize(dst_frames * dst_ch);
        for (size_t i = 0; i < dst_frames; ++i) {
            float src_pos = (static_cast<float>(i) * src_rate) / dst_rate;
            size_t idx = static_cast<size_t>(src_pos);
            float frac = src_pos - static_cast<float>(idx);
            int16_t s0 = mono_pcm[std::min(idx, src_frames - 1)];
            int16_t s1 = mono_pcm[std::min(idx + 1, src_frames - 1)];
            int16_t sample = static_cast<int16_t>(s0 + (s1 - s0) * frac);
            if (dst_ch == 2) {
                resampled_pcm[2 * i] = sample;
                resampled_pcm[2 * i + 1] = sample;
            } else {
                resampled_pcm[i] = sample;
            }
        }

        if (!codec->output_enabled()) {
            codec->EnableOutput(true);
        }
        codec->OutputData(resampled_pcm);
    }

    // 通知下载线程退出并等待它安全结束，防止释放环形缓冲时崩溃
    dl_stop.store(true);
    while (!dl_done.load()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_mp3_dec_close(dec_handle);
    rb.Free();
    ESP_LOGI(TAG, "Playback finished: %s", title.c_str());
}
