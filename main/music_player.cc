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
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

static const char* TAG = "MusicPlayer";
static const char* DEFAULT_MUSIC_API =
    "https://api.vkeys.cn/v2/music/netease?word=%s&choose=1&quality=4\n"
    "https://api.vkeys.cn/v2/music/tencent?word=%s&choose=1&quality=4";

namespace {

struct PsramRingBuffer {
    uint8_t* data = nullptr;
    size_t capacity = 512 * 1024;  // 利用 8MB PSRAM 扩大缓冲，彻底消除高码率/D盘卡顿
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
    std::vector<uint8_t> tmp(8192);

    if (args->is_local) {
        FILE* fp = fopen(args->target.c_str(), "rb");
        if (fp) {
            while (!args->stop_flag->load()) {
                size_t free_sp = args->rb->FreeSpace();
                if (free_sp < 2048) {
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
            if (opened) {
                auto status = http->GetStatusCode();
                if (status && (*status == 200 || *status == 206)) {
                    while (!args->stop_flag->load()) {
                        size_t free_sp = args->rb->FreeSpace();
                        if (free_sp < 4096) {
                            vTaskDelay(pdMS_TO_TICKS(10));
                            continue;
                        }
                        size_t to_read = std::min(tmp.size(), free_sp);
                        auto ret = http->Read(reinterpret_cast<char*>(tmp.data()), to_read);
                        if (!ret || *ret <= 0) break;
                        args->rb->Write(tmp.data(), static_cast<size_t>(*ret));
                    }
                } else {
                    ESP_LOGE(TAG, "Download task unexpected status: %s", args->target.c_str());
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

bool IsLocalLanUrl(const std::string& url) {
    return url.find("://192.168.") != std::string::npos ||
           url.find("://127.") != std::string::npos ||
           url.find("://10.") != std::string::npos ||
           url.find("://172.") != std::string::npos;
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

std::vector<FavoriteSong> MusicPlayer::LoadFavorites() {
    std::vector<FavoriteSong> favs;
    Settings settings("music", false);
    std::string json_str = settings.GetString("favs");
    if (json_str.empty()) return favs;

    cJSON* arr = cJSON_Parse(json_str.c_str());
    if (!cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        return favs;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        cJSON* s = cJSON_GetObjectItem(item, "s");
        cJSON* a = cJSON_GetObjectItem(item, "a");
        cJSON* i = cJSON_GetObjectItem(item, "i");
        if (cJSON_IsString(s) && s->valuestring) {
            FavoriteSong f;
            f.song = s->valuestring;
            f.artist = (cJSON_IsString(a) && a->valuestring) ? a->valuestring : "";
            f.index = cJSON_IsNumber(i) ? i->valueint : 1;
            favs.push_back(f);
        }
    }
    cJSON_Delete(arr);
    return favs;
}

void MusicPlayer::SaveFavorites(const std::vector<FavoriteSong>& favs) {
    cJSON* arr = cJSON_CreateArray();
    for (const auto& f : favs) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "s", f.song.c_str());
        cJSON_AddStringToObject(obj, "a", f.artist.c_str());
        cJSON_AddNumberToObject(obj, "i", f.index);
        cJSON_AddItemToArray(arr, obj);
    }
    char* str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (str) {
        Settings settings("music", true);
        settings.SetString("favs", str);
        free(str);
    }
}

bool MusicPlayer::ResolveOnlineUrl(const std::string& song_name, const std::string& artist, int index,
                                   std::string& out_url, std::string& out_title) {
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return false;

    std::string keyword = artist.empty() ? song_name : (song_name + " " + artist);
    std::string all_apis = GetApiUrl();

    std::vector<std::string> api_list;
    size_t start = 0;
    while (start < all_apis.size()) {
        size_t end = all_apis.find('\n', start);
        std::string line = (end == std::string::npos) ? all_apis.substr(start) : all_apis.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        while (!line.empty() && line.front() == ' ') line.erase(line.begin());
        if (!line.empty()) api_list.push_back(line);
        if (end == std::string::npos) break;
        start = end + 1;
    }

    auto extract_str = [](cJSON* obj, const char* key) -> std::string {
        if (!obj) return "";
        cJSON* item = cJSON_GetObjectItem(obj, key);
        return (cJSON_IsString(item) && item->valuestring) ? std::string(item->valuestring) : "";
    };

    // 校验 1：元数据判断（时长 <= 45 秒 或 体积 < 1MB）
    auto is_preview_track = [&](cJSON* data) -> bool {
        if (!data) return false;
        std::string t_str = extract_str(data, "time");
        if (!t_str.empty()) {
            int mins = 0, secs = 0;
            if (sscanf(t_str.c_str(), "%d:%d", &mins, &secs) == 2) {
                int total_sec = mins * 60 + secs;
                if (total_sec > 0 && total_sec <= 45) return true;
            }
        }
        std::string s_str = extract_str(data, "size");
        if (!s_str.empty()) {
            float val = strtof(s_str.c_str(), nullptr);
            if (s_str.find("KB") != std::string::npos || s_str.find("kb") != std::string::npos) {
                if (val > 0.0f && val < 1024.0f) return true;
            } else if (s_str.find("MB") != std::string::npos || s_str.find("mb") != std::string::npos) {
                if (val > 0.0f && val < 1.0f) return true;
            }
        }
        return false;
    };

    // 校验 2：向公网音频直链探测第 1.2MB 字节，防止接口伪报完整时长但实际返回 30 秒试听链接
    auto is_small_audio_file = [&](const std::string& audio_url) -> bool {
        if (IsLocalLanUrl(audio_url)) return false;  // 局域网电脑 D 盘歌曲直接放行
        auto probe = network->CreateHttp(4);
        if (!probe) return false;
        probe->SetTimeout(3000);
        probe->SetHeader("User-Agent", "Mozilla/5.0");
        probe->SetHeader("Range", "bytes=1200000-1200003");
        bool is_small = false;
        if (auto opened = probe->Open("GET", audio_url); opened) {
            auto st = probe->GetStatusCode();
            if (st && *st == 416) {
                is_small = true;
            } else if (st && *st == 200) {
                size_t len = probe->GetBodyLength();
                if (len > 0 && len < 1200000) {
                    is_small = true;
                }
            }
        }
        probe->Close();
        return is_small;
    };

    std::string fallback_url;
    std::string fallback_title;

    for (size_t i = 0; i < api_list.size(); ++i) {
        bool is_lan_api = IsLocalLanUrl(api_list[i]);
        bool has_choose = (api_list[i].find("choose=1") != std::string::npos);
        // 公网音源默认点歌时自动顺延查前 5 个版本；局域网 D 盘只查 1 次
        int max_attempts = (index <= 1 && has_choose && !is_lan_api) ? 5 : 1;

        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            int cur_choose = (index > 1) ? index : (1 + attempt);
            std::string req_url = api_list[i];

            size_t pos = req_url.find("%s");
            if (pos != std::string::npos) {
                req_url.replace(pos, 2, UrlEncode(keyword));
            } else {
                req_url += UrlEncode(keyword);
            }
            if (cur_choose > 1) {
                size_t cpos = req_url.find("choose=1");
                if (cpos != std::string::npos) {
                    req_url.replace(cpos, 8, "choose=" + std::to_string(cur_choose));
                }
            }

            ESP_LOGI(TAG, "Trying music source [%u/%u] (choose=%d): %s",
                     static_cast<unsigned>(i + 1), static_cast<unsigned>(api_list.size()),
                     cur_choose, req_url.c_str());

            auto http = network->CreateHttp(4);
            if (!http) break;
            http->SetTimeout(is_lan_api ? 3000 : 6000);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            if (auto opened = http->Open("GET", req_url); !opened) {
                http->Close();
                break;  // 连接失败/超时（如电脑未开机），立刻切下一个音源
            }
            auto status = http->GetStatusCode();
            if (!status || *status != 200) {
                http->Close();
                break;
            }

            std::string body = http->ReadAll();
            http->Close();

            cJSON* root = cJSON_Parse(body.c_str());
            if (!root) continue;

            cJSON* data = cJSON_GetObjectItem(root, "data");
            if (cJSON_IsArray(data) && cJSON_GetArraySize(data) > 0) {
                data = cJSON_GetArrayItem(data, 0);
            }

            std::string candidate_url = extract_str(data, "url");
            if (candidate_url.empty()) candidate_url = extract_str(data, "audio_url");
            if (candidate_url.empty()) candidate_url = extract_str(root, "url");
            if (candidate_url.empty()) candidate_url = extract_str(root, "audio_url");

            if (!candidate_url.empty()) {
                std::string candidate_title = song_name;
                std::string api_title = extract_str(data, "song");
                if (api_title.empty()) api_title = extract_str(data, "name");
                if (api_title.empty()) api_title = extract_str(data, "title");
                std::string api_singer = extract_str(data, "singer");
                if (api_singer.empty()) api_singer = extract_str(data, "artist");
                if (!api_title.empty()) {
                    candidate_title = api_singer.empty() ? api_title : (api_title + " - " + api_singer);
                }

                // 若用户未手动指定版本，且元数据或真实体积判定为 30 秒试听版，跳过并继续找完整免费版
                if (index <= 1 && !is_lan_api &&
                    (is_preview_track(data) || is_small_audio_file(candidate_url))) {
                    ESP_LOGW(TAG, "Skipping 30s preview track (choose=%d): %s",
                             cur_choose, candidate_title.c_str());
                    if (fallback_url.empty()) {
                        fallback_url = candidate_url;
                        fallback_title = candidate_title;
                    }
                    cJSON_Delete(root);
                    continue;
                }

                out_url = candidate_url;
                out_title = candidate_title;
                cJSON_Delete(root);
                return true;
            }
            cJSON_Delete(root);
        }
    }

    // 所有音源都只有试听版时，兜底播放第一个可用的试听版
    if (!fallback_url.empty()) {
        out_url = fallback_url;
        out_title = fallback_title;
        return true;
    }

    return false;
}

std::string MusicPlayer::ManageFavorites(const std::string& action, const std::string& song_name) {
    auto favs = LoadFavorites();

    if (action == "add") {
        FavoriteSong cur;
        {
            std::lock_guard<std::mutex> lock(meta_mtx_);
            cur = current_song_;
        }
        if (cur.song.empty()) {
            return "当前没有正在播放的在线歌曲，先点一首歌再收藏吧。";
        }
        for (const auto& f : favs) {
            if (f.song == cur.song && f.artist == cur.artist && f.index == cur.index) {
                return "《" + cur.song + "》已经在你的收藏夹里了。";
            }
        }
        if (favs.size() >= 20) {
            favs.erase(favs.begin());
        }
        favs.push_back(cur);
        SaveFavorites(favs);
        return "已将《" + cur.song + "》加入本地收藏夹（共 " + std::to_string(favs.size()) + " 首）。";
    }

    if (action == "list") {
        if (favs.empty()) return "你的本地收藏夹还是空的。";
        std::string res = "本地收藏夹共有 " + std::to_string(favs.size()) + " 首歌：";
        for (size_t i = 0; i < favs.size(); ++i) {
            if (i > 0) res += "、";
            res += favs[i].song;
        }
        return res;
    }

    if (action == "remove") {
        if (song_name.empty()) return "请告诉我要删除哪首歌。";
        size_t before = favs.size();
        favs.erase(std::remove_if(favs.begin(), favs.end(), [&](const FavoriteSong& f) {
            return f.song.find(song_name) != std::string::npos;
        }), favs.end());
        if (favs.size() == before) return "收藏夹里没找到《" + song_name + "》。";
        SaveFavorites(favs);
        return "已将《" + song_name + "》从收藏夹移除。";
    }

    if (action == "play_loop") {
        if (favs.empty()) return "你的收藏夹还是空的，听歌时喊我收藏就可以加入。";
        Stop();
        stop_requested_.store(false);
        playing_.store(true);
        auto* params = new PlayTaskParams{false, true, "", "我的收藏夹"};
        if (xTaskCreate(PlayTaskEntry, "music_play", 8192, params, 5, &task_handle_) != pdPASS) {
            delete params;
            playing_.store(false);
            return "启动收藏夹循环播放失败。";
        }
        return "好的，马上开始列表循环播放你的收藏夹（共 " + std::to_string(favs.size()) + " 首）。";
    }

    return "不支持的收藏夹操作。";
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

    auto* params = new PlayTaskParams{true, false, path, filename};
    if (xTaskCreate(PlayTaskEntry, "music_play", 8192, params, 5, &task_handle_) != pdPASS) {
        delete params;
        playing_.store(false);
        return "启动本地播放器失败（内存不足）。";
    }
    return "好的，马上播放本地歌曲：" + filename;
}

std::string MusicPlayer::PlayOnline(const std::string& song_name, const std::string& artist, int index) {
    std::string mp3_url;
    std::string title;
    if (!ResolveOnlineUrl(song_name, artist, index, mp3_url, title)) {
        return "所有在线音源均未找到《" + song_name + "》的可用链接。";
    }

    {
        std::lock_guard<std::mutex> lock(meta_mtx_);
        current_song_ = {song_name, artist, index};
    }

    Stop();
    stop_requested_.store(false);
    playing_.store(true);

    auto* params = new PlayTaskParams{false, false, mp3_url, title};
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
    // 等待云端回复语音开始并说完，避免语音与音乐撞车
    vTaskDelay(pdMS_TO_TICKS(1500));
    for (int i = 0; i < 120 && !stop_requested_.load(); ++i) {
        auto state = Application::GetInstance().GetDeviceState();
        if (state == kDeviceStateIdle || state == kDeviceStateListening) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (stop_requested_.load()) return;

    // 规范发送 StopListening（由主线程状态机发包并切回 Idle），防止麦克风把歌声当人声
    Application::GetInstance().Schedule([]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateListening) {
            app.StopListening();
        }
    });

    // 延迟 1.2 秒，等 AI 语音尾音与音频播放队列彻底排空后再开播音乐，消除电波杂音
    vTaskDelay(pdMS_TO_TICKS(1200));
    if (stop_requested_.load()) return;

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (params.is_fav_loop) {
        auto favs = LoadFavorites();
        size_t idx = 0;
        int fail_streak = 0;
        int max_fails = std::max<int>(5, static_cast<int>(favs.size()) * 2);
        while (!stop_requested_.load() && !favs.empty()) {
            const auto& f = favs[idx % favs.size()];
            std::string url, title;
            if (ResolveOnlineUrl(f.song, f.artist, f.index, url, title)) {
                fail_streak = 0;
                {
                    std::lock_guard<std::mutex> lock(meta_mtx_);
                    current_song_ = f;
                }
                std::string ui_msg = "♪ 收藏循环：" + title;
                Application::GetInstance().Schedule([ui_msg]() {
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) display->SetChatMessage("assistant", ui_msg.c_str());
                });
                StreamAndDecode(false, url, title);
                if (!stop_requested_.load()) {
                    vTaskDelay(pdMS_TO_TICKS(300));
                }
            } else {
                if (++fail_streak >= max_fails) break;
                vTaskDelay(pdMS_TO_TICKS(1500));  // 遇限流或网络抖动稍等再重试
            }
            idx++;
        }
    } else {
        std::string ui_msg = "♪ 正在播放：" + params.title;
        Application::GetInstance().Schedule([ui_msg]() {
            auto display = Board::GetInstance().GetDisplay();
            if (display) display->SetChatMessage("assistant", ui_msg.c_str());
        });
        StreamAndDecode(params.is_local, params.target, params.title);
    }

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

    std::atomic<bool> dl_stop{false};
    std::atomic<bool> dl_done{false};
    auto* dl_args = new DownloadTaskArgs{&rb, &dl_stop, &dl_done, is_local, target};
    if (xTaskCreate(DownloadTaskEntry, "music_dl", 6144, dl_args, 5, nullptr) != pdPASS) {
        delete dl_args;
        esp_mp3_dec_close(dec_handle);
        rb.Free();
        return;
    }

    // 预缓冲 64KB（高码率 MP3 约 1.6~2 秒余量），避免开播即卡顿
    for (int i = 0; i < 500 && !stop_requested_.load(); ++i) {
        if (rb.Available() >= 65536 || rb.IsEof()) break;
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
                // 缓冲见底时短暂等待回血，防止连续碎片化卡顿
                if (buf_len == 0) {
                    for (int w = 0; w < 100 && !stop_requested_.load() && !rb.IsEof(); ++w) {
                        if (rb.Available() >= 16384) break;
                        vTaskDelay(pdMS_TO_TICKS(10));
                    }
                } else {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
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

        // 一旦检测到 AI 语音或聆听启动，立刻主动让出 I2S 喇叭通道，绝不和人声打架出电波声
        auto dev_state = Application::GetInstance().GetDeviceState();
        if (dev_state == kDeviceStateSpeaking || dev_state == kDeviceStateListening) {
            ESP_LOGI(TAG, "Voice active (%d), yielding audio output", static_cast<int>(dev_state));
            stop_requested_.store(true);
            break;
        }

        if (!codec->output_enabled()) {
            codec->EnableOutput(true);
        }
        codec->OutputData(resampled_pcm);
    }

    // 正常播完时冲刷一段全 0 静音，消除结尾“呲”声杂音
    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
        std::vector<int16_t> silence(1024, 0);
        codec->OutputData(silence);
    }

    dl_stop.store(true);
    while (!dl_done.load()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_mp3_dec_close(dec_handle);
    rb.Free();
    ESP_LOGI(TAG, "Playback finished: %s", title.c_str());
}
