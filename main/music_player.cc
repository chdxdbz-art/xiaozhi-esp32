#include "music_player.h"
#include "alarm_manager.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "sd_novel_manager.h"
#include "settings.h"
#ifdef HAVE_LVGL
#include "lvgl_image.h"
#endif

#include "esp_mp3_dec.h"
#include <cJSON.h>
#include <dirent.h>
#include <sys/stat.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

static const char* TAG = "MusicPlayer";
// 默认音源顺序：
// 1. 本地 SD 卡（PlayOnline 开头 <1ms 极速匹配）
// 2. 电脑端 D:\Music + 在线代搜（先 0.35s 探活 /ping，关机秒跳过，开机最多等 2.5s）
// 3. 小智自搜第一位：网易云（先直连网易云公开 HTTP 极速源，再走 vkeys 网易云兜底）
// 4. 小智自搜第二位：酷我（GD 聚合源，128k MP3）
static const char* DEFAULT_MUSIC_API =
    "http://192.168.1.3:5000/music?word=%s&choose=1\n"
    "http://music.163.com/api/search/get/web?s=%s&type=1&limit=6&offset=0\n"
    "https://api.vkeys.cn/v2/music/netease?word=%s&choose=1&quality=2\n"
    "https://music-api.gdstudio.xyz/api.php?types=search&source=kuwo&name=%s&count=5&pages=1";

namespace {

struct LyricLine {
    uint64_t time_ms;
    std::string text;
};

std::mutex g_meta_mtx;
std::string g_current_cover_url;
std::string g_current_lrc_raw;
std::vector<LyricLine> g_current_lyrics;
std::atomic<bool> g_current_has_cover{false};
std::atomic<uint32_t> g_track_epoch{0};

BaseType_t CreatePinnedOrNormalTask(TaskFunction_t fn, const char* name, uint32_t stack_bytes,
                                    void* arg, UBaseType_t prio, TaskHandle_t* handle,
                                    BaseType_t core_id) {
#if CONFIG_SOC_CPU_CORES_NUM > 1
    return xTaskCreatePinnedToCore(fn, name, stack_bytes, arg, prio, handle, core_id);
#else
    (void)core_id;
    return xTaskCreate(fn, name, stack_bytes, arg, prio, handle);
#endif
}

size_t Utf8CharLenMusic(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

int CalcHalfWidthUnits(const std::string& s) {
    int units = 0;
    for (size_t i = 0; i < s.size(); ) {
        size_t clen = Utf8CharLenMusic(static_cast<unsigned char>(s[i]));
        if (i + clen > s.size()) break;
        units += (clen >= 3) ? 2 : 1;
        i += clen;
    }
    return units;
}

int EstimateWrappedLines(const std::string& s, int units_per_line) {
    if (s.empty()) return 0;
    int u = CalcHalfWidthUnits(s);
    return std::max(1, (u + units_per_line - 1) / units_per_line);
}

std::string TruncateByUnits(const std::string& s, int max_units, bool strip_sep_before_dots) {
    if (CalcHalfWidthUnits(s) <= max_units) return s;
    int limit = std::max(2, max_units - 2);  // 为 "…" 留 2 单位宽度
    int units = 0;
    size_t cut = 0;
    for (size_t i = 0; i < s.size(); ) {
        size_t clen = Utf8CharLenMusic(static_cast<unsigned char>(s[i]));
        if (i + clen > s.size()) break;
        int w = (clen >= 3) ? 2 : 1;
        if (units + w > limit) break;
        units += w;
        i += clen;
        cut = i;
    }
    std::string out = s.substr(0, cut);
    if (strip_sep_before_dots) {
        while (!out.empty()) {
            char b = out.back();
            if (b == '/' || b == ',' || b == ' ' || b == '-' || b == '&') {
                out.pop_back();
            } else if (out.size() >= 3 &&
                       static_cast<unsigned char>(out[out.size() - 3]) == 0xE3 &&
                       static_cast<unsigned char>(out[out.size() - 2]) == 0x80 &&
                       static_cast<unsigned char>(out[out.size() - 1]) == 0x81) {
                // 中文顿号 "、"
                out.resize(out.size() - 3);
            } else {
                break;
            }
        }
    }
    return out + "…";
}

std::string StripMp3Suffix(std::string s) {
    if (s.size() > 4) {
        std::string ext = s.substr(s.size() - 4);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".mp3") {
            s.resize(s.size() - 4);
        }
    }
    return s;
}

void SplitSongAndArtist(const std::string& raw_title, std::string& out_song, std::string& out_artist) {
    std::string clean = StripMp3Suffix(raw_title);
    size_t sep = clean.find(" - ");
    if (sep != std::string::npos) {
        out_song = clean.substr(0, sep);
        out_artist = clean.substr(sep + 3);
    } else {
        out_song = clean;
        out_artist.clear();
    }
    while (!out_song.empty() && out_song.back() == ' ') out_song.pop_back();
    while (!out_artist.empty() && out_artist.front() == ' ') out_artist.erase(out_artist.begin());
    while (!out_artist.empty() && out_artist.back() == ' ') out_artist.pop_back();
}

// 组装音乐彩屏文本：
// 1. 歌名完整显示（不截断）
// 2. 歌手最多显示 2 行，超出部分静态截断加 "…"（防止十多个合唱歌手挤占封面/表情与歌词）
// 3. 有歌词时固定显示 3 句（上一句 / ▶当前句 / 下一句），并按可视行预算保底不挤出屏幕
std::string BuildMusicDisplayText(const std::string& raw_title,
                                  const std::vector<LyricLine>& lyrics,
                                  int cur_idx,
                                  bool is_single_loop) {
    std::string song;
    std::string artist;
    SplitSongAndArtist(raw_title, song, artist);

    constexpr int kUnitsPerLine = 26;
    constexpr int kMaxArtistUnits = 46;  // 最多约 2 行（~23 个汉字），超出省略

    std::string header = "♪ " + song;
    int header_lines = EstimateWrappedLines(header, kUnitsPerLine);

    if (!artist.empty()) {
        std::string short_artist = TruncateByUnits(artist, kMaxArtistUnits, true);
        header += "\n" + short_artist;
        header_lines += EstimateWrappedLines(short_artist, kUnitsPerLine);
    }

    if (lyrics.empty()) {
        header += is_single_loop ? "\n（单曲循环 · 无歌词）" : "\n（无歌词）";
        return header;
    }

    int n = static_cast<int>(lyrics.size());
    int start_i = 0;
    int end_i = std::min(n, 3);
    if (n > 3) {
        if (cur_idx <= 0) {
            start_i = 0;
            end_i = 3;
        } else if (cur_idx >= n - 1) {
            start_i = n - 3;
            end_i = n;
        } else {
            start_i = cur_idx - 1;
            end_i = cur_idx + 2;
        }
    }

    std::vector<std::string> lrc_items;
    std::vector<bool> is_cur;
    lrc_items.reserve(3);
    is_cur.reserve(3);
    for (int k = start_i; k < end_i; ++k) {
        bool active = (k == cur_idx);
        lrc_items.push_back(active ? ("▶ " + lyrics[static_cast<size_t>(k)].text)
                                   : lyrics[static_cast<size_t>(k)].text);
        is_cur.push_back(active);
    }

    // 底部 178px 区域约可完整容纳 8 行文字；优先保留完整歌名与当前句歌词
    int lrc_budget = std::max(3, 8 - header_lines);
    auto total_lrc_lines = [&]() -> int {
        int sum = 0;
        for (const auto& s : lrc_items) sum += EstimateWrappedLines(s, kUnitsPerLine);
        return sum;
    };

    if (total_lrc_lines() > lrc_budget) {
        for (size_t i = 0; i < lrc_items.size(); ++i) {
            if (!is_cur[i]) {
                lrc_items[i] = TruncateByUnits(lrc_items[i], kUnitsPerLine - 2, false);
            }
        }
    }
    if (total_lrc_lines() > lrc_budget) {
        int other_lines = static_cast<int>(lrc_items.size()) - 1;
        int cur_max_lines = std::max(1, lrc_budget - other_lines);
        int cur_max_units = cur_max_lines * kUnitsPerLine - 2;
        for (size_t i = 0; i < lrc_items.size(); ++i) {
            if (is_cur[i]) {
                lrc_items[i] = TruncateByUnits(lrc_items[i], cur_max_units, false);
            }
        }
    }

    std::string out = header;
    for (const auto& line : lrc_items) {
        out += "\n" + line;
    }
    return out;
}

template <typename HttpT>
std::string GetLocationHeader(HttpT* http) {
    if (!http) return "";
    if constexpr (requires { http->GetResponseHeader(std::string("Location")); }) {
        auto read_hdr = [&](const char* key) -> std::string {
            auto val = http->GetResponseHeader(std::string(key));
            if constexpr (std::is_convertible_v<decltype(val), std::string>) {
                return std::string(val);
            } else if constexpr (requires { static_cast<bool>(val); std::string(*val); }) {
                return val ? std::string(*val) : std::string();
            } else {
                return "";
            }
        };
        std::string loc = read_hdr("Location");
        if (loc.empty()) loc = read_hdr("location");
        return loc;
    } else {
        return "";
    }
}

struct PsramRingBuffer {
    uint8_t* data = nullptr;
    size_t capacity = 512 * 1024;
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
    std::atomic<bool>* pause_flag;
    std::atomic<bool>* done_flag;
    bool is_local;
    std::string target;
};

void DownloadTaskEntry(void* arg) {
    auto* args = static_cast<DownloadTaskArgs*>(arg);

    if (args->is_local) {
        // 本地 SD 卡采用 32KB 大块低频突发读取，降低 SPI2/FATFS 频繁锁竞争导致的播放卡顿
        std::vector<uint8_t> tmp(32768);
        FILE* fp = fopen(args->target.c_str(), "rb");
        if (fp) {
            while (!args->stop_flag->load()) {
                if (args->pause_flag->load()) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                size_t avail = args->rb->Available();
                size_t free_sp = args->rb->FreeSpace();
                if (avail >= 384 * 1024 || (free_sp < tmp.size() && avail >= 65536)) {
                    vTaskDelay(pdMS_TO_TICKS(30));
                    continue;
                }
                if (free_sp < 2048) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                size_t to_read = std::min(tmp.size(), free_sp);
                size_t got = fread(tmp.data(), 1, to_read, fp);
                if (got == 0) break;
                args->rb->Write(tmp.data(), got);
                vTaskDelay(1);
            }
            fclose(fp);
        }
    } else {
        std::vector<uint8_t> tmp(8192);
        auto network = Board::GetInstance().GetNetwork();
        std::string current_url = args->target;
        uint64_t downloaded_bytes = 0;
        uint64_t total_size = 0;
        int retry_count = 0;
        int redirect_count = 0;
        bool stream_eof = false;

        while (!args->stop_flag->load() && !stream_eof && network) {
            if (args->pause_flag->load()) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (args->rb->Available() > 448 * 1024) {
                vTaskDelay(pdMS_TO_TICKS(30));
                continue;
            }

            auto http = network->CreateHttp(4);
            if (!http) break;
            http->SetTimeout(15000);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            if (downloaded_bytes > 0) {
                http->SetHeader("Range", "bytes=" + std::to_string(downloaded_bytes) + "-");
            }

            if (auto opened = http->Open("GET", current_url); !opened) {
                http->Close();
                if (++retry_count <= 3 && downloaded_bytes > 0) {
                    vTaskDelay(pdMS_TO_TICKS(400));
                    continue;
                }
                break;
            }

            auto status = http->GetStatusCode();
            if (status && (*status == 301 || *status == 302 || *status == 303 || *status == 307 || *status == 308)) {
                std::string loc = GetLocationHeader(http.get());
                http->Close();
                if (!loc.empty() && redirect_count < 4) {
                    if (loc.rfind("//", 0) == 0) loc = "http:" + loc;
                    current_url = loc;
                    redirect_count++;
                    continue;
                }
                ESP_LOGW(TAG, "Stream HTTP redirect failed, status=%d", *status);
                break;
            }

            if (!status || (*status != 200 && *status != 206)) {
                ESP_LOGW(TAG, "Stream HTTP failed, status=%d", status ? *status : -1);
                http->Close();
                break;
            }

            size_t body_len = http->GetBodyLength();
            if (*status == 200 && body_len > 0 && total_size == 0) {
                total_size = body_len;
            } else if (*status == 206 && body_len > 0 && total_size == 0) {
                total_size = downloaded_bytes + body_len;
            }

            uint64_t skip_bytes = (*status == 200 && downloaded_bytes > 0) ? downloaded_bytes : 0;
            bool paused_mid_stream = false;
            bool need_retry = false;

            while (!args->stop_flag->load()) {
                if (args->pause_flag->load()) {
                    paused_mid_stream = true;
                    break;
                }
                if (args->rb->Available() > 448 * 1024) {
                    vTaskDelay(pdMS_TO_TICKS(30));
                    continue;
                }
                size_t free_sp = args->rb->FreeSpace();
                if (free_sp < 4096) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                size_t to_read = std::min(tmp.size(), free_sp);
                auto ret = http->Read(reinterpret_cast<char*>(tmp.data()), to_read);
                if (!ret || *ret <= 0) {
                    if (total_size > 0 && downloaded_bytes < total_size && retry_count < 3) {
                        need_retry = true;
                    } else {
                        stream_eof = true;
                    }
                    break;
                }
                retry_count = 0;
                size_t got = static_cast<size_t>(*ret);
                if (skip_bytes > 0) {
                    if (skip_bytes >= got) {
                        skip_bytes -= got;
                        continue;
                    } else {
                        size_t offset = static_cast<size_t>(skip_bytes);
                        skip_bytes = 0;
                        args->rb->Write(tmp.data() + offset, got - offset);
                        downloaded_bytes += (got - offset);
                    }
                } else {
                    args->rb->Write(tmp.data(), got);
                    downloaded_bytes += got;
                }
            }
            http->Close();
            if (paused_mid_stream) {
                retry_count = 0;
                continue;
            }
            if (need_retry) {
                retry_count++;
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            break;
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

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// 极速检查已挂载的 SD 卡里是否已有匹配歌曲（不触发耗时的重新挂载，未插卡 <1ms 直接返回空）
std::string FindLocalSdSongFast(const std::string& song_name, const std::string& artist) {
    if (song_name.empty()) return "";
    DIR* dir = opendir("/sdcard");
    if (!dir) return "";

    std::string key_song = ToLowerAscii(song_name);
    std::string key_artist = ToLowerAscii(artist);
    std::string best_match;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (name.size() <= 4) continue;
        std::string low = ToLowerAscii(name);
        if (low.compare(low.size() - 4, 4, ".mp3") != 0) continue;
        if (low.find(key_song) != std::string::npos) {
            if (!key_artist.empty() && low.find(key_artist) != std::string::npos) {
                best_match = name;
                break;
            }
            if (best_match.empty()) {
                best_match = name;
            }
        }
    }
    closedir(dir);
    return best_match;
}

bool IsLocalLanUrl(const std::string& url) {
    return url.find("://192.168.") != std::string::npos ||
           url.find("://127.") != std::string::npos ||
           url.find("://10.") != std::string::npos ||
           url.find("://172.") != std::string::npos;
}

bool IsUnsupportedAudioFormat(const std::string& url) {
    std::string low = ToLowerAscii(url);
    return low.find(".m4a") != std::string::npos ||
           low.find(".flac") != std::string::npos ||
           low.find(".ogg") != std::string::npos ||
           low.find(".aac") != std::string::npos ||
           low.find(".ape") != std::string::npos;
}

std::string OptimizeCoverUrl(std::string url) {
    if (url.empty()) return "";
    if (url.find("music.126.net") != std::string::npos && url.find("param=") == std::string::npos) {
        url += "?param=160y160";
    }
    size_t pos = url.find("T002R300x300");
    if (pos != std::string::npos) url.replace(pos, 12, "T002R150x150");
    pos = url.find("T002R500x500");
    if (pos != std::string::npos) url.replace(pos, 12, "T002R150x150");
    pos = url.find("T002R800x800");
    if (pos != std::string::npos) url.replace(pos, 12, "T002R150x150");
    return url;
}

bool FileExistsRegular(const std::string& path) {
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

void FindLocalMediaSidecars(const std::string& mp3_path, std::string& out_cover, std::string& out_lrc) {
    out_cover.clear();
    out_lrc.clear();
    if (mp3_path.empty()) return;

    std::string base = StripMp3Suffix(mp3_path);
    const std::string cover_candidates[] = {
        base + ".png", base + ".PNG", mp3_path + ".png"
    };
    for (const auto& c : cover_candidates) {
        if (FileExistsRegular(c)) {
            out_cover = c;
            break;
        }
    }
    const std::string lrc_candidates[] = {
        base + ".lrc", base + ".LRC", mp3_path + ".lrc"
    };
    for (const auto& l : lrc_candidates) {
        if (FileExistsRegular(l)) {
            out_lrc = l;
            break;
        }
    }
}

std::string FetchLrcText(const std::string& raw) {
    if (raw.empty()) return "";
    if (raw.rfind("/sdcard/", 0) == 0) {
        FILE* fp = fopen(raw.c_str(), "rb");
        if (!fp) return "";
        std::string out;
        char buf[512];
        while (out.size() < 32768) {
            size_t r = fread(buf, 1, sizeof(buf), fp);
            if (r == 0) break;
            out.append(buf, r);
        }
        fclose(fp);
        if (out.size() >= 3 &&
            static_cast<unsigned char>(out[0]) == 0xEF &&
            static_cast<unsigned char>(out[1]) == 0xBB &&
            static_cast<unsigned char>(out[2]) == 0xBF) {
            out.erase(0, 3);
        }
        ESP_LOGI(TAG, "Loaded local LRC: %s (%u bytes)", raw.c_str(), (unsigned)out.size());
        return out;
    }
    if (raw.rfind("http://", 0) != 0 && raw.rfind("https://", 0) != 0) {
        return raw;
    }
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return "";
    auto http = network->CreateHttp(3);
    if (!http) return "";
    http->SetTimeout(2500);
    http->SetHeader("User-Agent", "Mozilla/5.0");
    std::string out;
    if (auto opened = http->Open("GET", raw); opened) {
        auto status = http->GetStatusCode();
        if (status && *status == 200) {
            char buf[512];
            while (out.size() < 24576) {
                auto r = http->Read(buf, sizeof(buf));
                if (!r || *r <= 0) break;
                out.append(buf, static_cast<size_t>(*r));
            }
        }
    }
    http->Close();

    // 兼容网易云官方 {"lrc":{"lyric":"..."}} 与 GD 聚合 {"lyric":"..."}
    if (!out.empty() && out.front() == '{') {
        cJSON* root = cJSON_Parse(out.c_str());
        if (root) {
            cJSON* lrc = cJSON_GetObjectItem(root, "lrc");
            if (cJSON_IsObject(lrc)) {
                cJSON* inner = cJSON_GetObjectItem(lrc, "lyric");
                if (cJSON_IsString(inner) && inner->valuestring) {
                    out = inner->valuestring;
                }
            } else if (cJSON_IsString(lrc) && lrc->valuestring) {
                out = lrc->valuestring;
            } else {
                cJSON* direct = cJSON_GetObjectItem(root, "lyric");
                if (cJSON_IsString(direct) && direct->valuestring) {
                    out = direct->valuestring;
                }
            }
            cJSON_Delete(root);
        }
    }
    return out;
}

std::vector<LyricLine> ParseLrc(const std::string& lrc_text) {
    std::vector<LyricLine> lines;
    if (lrc_text.empty()) return lines;

    size_t pos = 0;
    while (pos < lrc_text.size()) {
        size_t end = lrc_text.find('\n', pos);
        std::string line = (end == std::string::npos) ? lrc_text.substr(pos) : lrc_text.substr(pos, end - pos);
        pos = (end == std::string::npos) ? lrc_text.size() : (end + 1);

        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;

        std::vector<uint64_t> timestamps;
        size_t cursor = 0;
        while (cursor < line.size() && line[cursor] == '[') {
            size_t close = line.find(']', cursor + 1);
            if (close == std::string::npos) break;
            std::string tag = line.substr(cursor + 1, close - cursor - 1);
            int mm = 0, ss = 0, frac = 0;
            size_t colon = tag.find(':');
            if (colon != std::string::npos && colon > 0 && std::isdigit(static_cast<unsigned char>(tag[0]))) {
                mm = std::atoi(tag.substr(0, colon).c_str());
                std::string sec_part = tag.substr(colon + 1);
                size_t dot = sec_part.find('.');
                if (dot != std::string::npos) {
                    ss = std::atoi(sec_part.substr(0, dot).c_str());
                    std::string fstr = sec_part.substr(dot + 1);
                    if (fstr.size() == 1) frac = std::atoi(fstr.c_str()) * 100;
                    else if (fstr.size() == 2) frac = std::atoi(fstr.c_str()) * 10;
                    else if (fstr.size() >= 3) frac = std::atoi(fstr.substr(0, 3).c_str());
                } else {
                    ss = std::atoi(sec_part.c_str());
                }
                timestamps.push_back(static_cast<uint64_t>(mm) * 60000ULL +
                                     static_cast<uint64_t>(ss) * 1000ULL +
                                     static_cast<uint64_t>(frac));
                cursor = close + 1;
            } else {
                break;
            }
        }

        if (timestamps.empty()) continue;
        std::string text = line.substr(cursor);
        while (!text.empty() && text.front() == ' ') text.erase(text.begin());
        if (text.empty()) continue;

        for (uint64_t ts : timestamps) {
            lines.push_back({ts, text});
        }
    }

    std::sort(lines.begin(), lines.end(),
              [](const LyricLine& a, const LyricLine& b) { return a.time_ms < b.time_ms; });
    return lines;
}

bool ShowSongCoverIfAvailable(const std::string& cover_url, uint32_t epoch) {
#ifdef HAVE_LVGL
    if (cover_url.empty()) return false;
    constexpr size_t kMaxCoverBytes = 98304;  // 96KB PSRAM 上限

    char* raw_buf = nullptr;
    size_t total_read = 0;

    if (cover_url.rfind("/sdcard/", 0) == 0) {
        FILE* fp = fopen(cover_url.c_str(), "rb");
        if (!fp) return false;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz <= 8 || static_cast<size_t>(sz) > kMaxCoverBytes) {
            ESP_LOGW(TAG, "Local cover skipped (size=%ld): %s", sz, cover_url.c_str());
            fclose(fp);
            return false;
        }
        size_t need = static_cast<size_t>(sz);
        raw_buf = static_cast<char*>(heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!raw_buf) {
            raw_buf = static_cast<char*>(heap_caps_malloc(need, MALLOC_CAP_8BIT));
        }
        if (!raw_buf) {
            ESP_LOGW(TAG, "Local cover alloc failed (%u bytes)", (unsigned)need);
            fclose(fp);
            return false;
        }
        total_read = fread(raw_buf, 1, need, fp);
        fclose(fp);
        ESP_LOGI(TAG, "Loaded local cover: %s (%u bytes)", cover_url.c_str(), (unsigned)total_read);
    } else {
        // 只拉取电脑端或公网 PNG，跳过固件无法解码的网易云/QQ JPG，避免卡顿和报错
        if (!IsLocalLanUrl(cover_url) &&
            cover_url.find(".png") == std::string::npos &&
            cover_url.find(".PNG") == std::string::npos) {
            return false;
        }
        auto network = Board::GetInstance().GetNetwork();
        if (!network) return false;

        auto http = network->CreateHttp(3);
        if (!http) return false;
        http->SetTimeout(3000);
        http->SetHeader("User-Agent", "Mozilla/5.0");
        if (auto opened = http->Open("GET", cover_url); !opened) {
            http->Close();
            return false;
        }
        auto status = http->GetStatusCode();
        if (!status || *status != 200) {
            http->Close();
            return false;
        }

        size_t content_length = http->GetBodyLength();
        if (content_length > kMaxCoverBytes) {
            ESP_LOGW(TAG, "HTTP cover too large (%u bytes)", (unsigned)content_length);
            http->Close();
            return false;
        }

        if (content_length > 0) {
            raw_buf = static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!raw_buf) {
                raw_buf = static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_8BIT));
            }
            if (!raw_buf) {
                ESP_LOGW(TAG, "Cover alloc failed (%u bytes)", (unsigned)content_length);
                http->Close();
                return false;
            }
            while (total_read < content_length) {
                auto ret = http->Read(raw_buf + total_read, content_length - total_read);
                if (!ret || *ret <= 0) break;
                total_read += static_cast<size_t>(*ret);
            }
        } else {
            // 兼容 Transfer-Encoding: chunked（GetBodyLength() == 0）
            std::vector<char> tmp;
            tmp.reserve(32768);
            char chunk[1024];
            bool overflow = false;
            while (true) {
                auto ret = http->Read(chunk, sizeof(chunk));
                if (!ret || *ret <= 0) break;
                size_t got = static_cast<size_t>(*ret);
                if (tmp.size() + got > kMaxCoverBytes) {
                    overflow = true;
                    break;
                }
                tmp.insert(tmp.end(), chunk, chunk + got);
            }
            if (!overflow && !tmp.empty()) {
                raw_buf = static_cast<char*>(heap_caps_malloc(tmp.size(), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (!raw_buf) {
                    raw_buf = static_cast<char*>(heap_caps_malloc(tmp.size(), MALLOC_CAP_8BIT));
                }
                if (raw_buf) {
                    std::memcpy(raw_buf, tmp.data(), tmp.size());
                    total_read = tmp.size();
                }
            }
        }
        http->Close();
    }

    if (!raw_buf || total_read == 0 || g_track_epoch.load() != epoch) {
        if (raw_buf) heap_caps_free(raw_buf);
        return false;
    }

    bool format_ok = false;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(raw_buf);
    if (total_read >= 8 && bytes[0] == 0x89 && bytes[1] == 0x50 && bytes[2] == 0x4E && bytes[3] == 0x47) {
        format_ok = true;
    } else if (total_read >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8) {
        bool is_progressive = false;
        for (size_t i = 2; i + 1 < total_read; ++i) {
            if (bytes[i] == 0xFF && bytes[i + 1] == 0xC2) {
                is_progressive = true;
                break;
            }
        }
        format_ok = !is_progressive;
    }
    if (!format_ok) {
        heap_caps_free(raw_buf);
        return false;
    }

    auto image = std::make_unique<LvglAllocatedImage>(raw_buf, total_read);
    if (!image->IsValid()) {
        return false;
    }
    LvglImage* ptr = image.release();
    Application::GetInstance().Schedule([ptr, epoch]() {
        std::unique_ptr<LvglImage> img(ptr);
        if (!MusicPlayer::GetInstance().IsPlaying() || g_track_epoch.load() != epoch) return;
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
            display->SetPreviewImage(std::move(img));
        }
    });
    return true;
#else
    (void)cover_url;
    (void)epoch;
    return false;
#endif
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

void MusicPlayer::PauseForVoice() {
    if (!playing_.load()) return;
    pause_start_us_.store(esp_timer_get_time());
    paused_for_voice_.store(true);
}

void MusicPlayer::Stop() {
    paused_for_voice_.store(false);
    stop_requested_.store(true);
    uint32_t stop_epoch = g_track_epoch.fetch_add(1) + 1;
    for (int i = 0; i < 60 && playing_.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    has_lyrics_.store(false);
    if (!AlarmManager::GetInstance().IsRinging()) {
        Application::GetInstance().Schedule([stop_epoch]() {
            if (g_track_epoch.load() != stop_epoch) return;
            auto display = Board::GetInstance().GetDisplay();
            if (display) {
#ifdef HAVE_LVGL
                display->SetPreviewImage(nullptr);
#endif
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    display->SetChatMessage("assistant", "");
                    display->SetEmotion("neutral");
                }
            }
        });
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

    // 整理音源队列：
    // 1. 局域网电脑源（0.35s 探活，关机瞬间跳过）
    // 2. 网易云（官方公开 HTTP 极速源 + vkeys 网易云）
    // 3. 酷我（GD 聚合源）
    // 自动剔除失效的 QQ 音乐源
    std::vector<std::string> lan_apis;
    std::vector<std::string> public_apis;
    bool has_netease_direct = false;
    bool has_netease_vkeys = false;
    bool has_kuwo_gd = false;

    size_t start = 0;
    while (start < all_apis.size()) {
        size_t end = all_apis.find('\n', start);
        std::string line = (end == std::string::npos) ? all_apis.substr(start) : all_apis.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        while (!line.empty() && line.front() == ' ') line.erase(line.begin());
        if (!line.empty()) {
            if (line.find("/tencent") != std::string::npos ||
                line.find("source=tencent") != std::string::npos) {
                // 跳过失效的 QQ 音乐接口
            } else {
                if (line.find("api.vkeys.cn") != std::string::npos) {
                    size_t qpos = line.find("quality=4");
                    if (qpos != std::string::npos) line.replace(qpos, 9, "quality=2");
                    qpos = line.find("quality=3");
                    if (qpos != std::string::npos) line.replace(qpos, 9, "quality=2");
                }
                if (line.find("music.163.com/api/search") != std::string::npos) has_netease_direct = true;
                if (line.find("api.vkeys.cn/v2/music/netease") != std::string::npos) has_netease_vkeys = true;
                if (line.find("source=kuwo") != std::string::npos) has_kuwo_gd = true;
                if (IsLocalLanUrl(line)) {
                    lan_apis.push_back(line);
                } else {
                    public_apis.push_back(line);
                }
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }

    std::vector<std::string> api_list;
    for (const auto& u : lan_apis) api_list.push_back(u);
    if (!has_netease_direct) {
        api_list.push_back("http://music.163.com/api/search/get/web?s=%s&type=1&limit=6&offset=0");
    }
    for (const auto& u : public_apis) api_list.push_back(u);
    if (!has_netease_vkeys) {
        api_list.push_back("https://api.vkeys.cn/v2/music/netease?word=%s&choose=1&quality=2");
    }
    if (!has_kuwo_gd) {
        api_list.push_back("https://music-api.gdstudio.xyz/api.php?types=search&source=kuwo&name=%s&count=5&pages=1");
    }

    auto extract_str = [](cJSON* obj, const char* key) -> std::string {
        if (!obj) return "";
        cJSON* item = cJSON_GetObjectItem(obj, key);
        if (cJSON_IsString(item) && item->valuestring) return std::string(item->valuestring);
        if (cJSON_IsNumber(item)) return std::to_string(static_cast<long long>(item->valuedouble));
        return "";
    };

    auto extract_artist_field = [](cJSON* obj) -> std::string {
        if (!obj) return "";
        cJSON* art = cJSON_GetObjectItem(obj, "artist");
        if (cJSON_IsString(art) && art->valuestring) return std::string(art->valuestring);
        if (cJSON_IsArray(art)) {
            std::string joined;
            cJSON* el = nullptr;
            cJSON_ArrayForEach(el, art) {
                if (cJSON_IsString(el) && el->valuestring && el->valuestring[0] != '\0') {
                    if (!joined.empty()) joined += "/";
                    joined += el->valuestring;
                }
            }
            return joined;
        }
        cJSON* arts = cJSON_GetObjectItem(obj, "artists");
        if (cJSON_IsArray(arts)) {
            std::string joined;
            cJSON* el = nullptr;
            cJSON_ArrayForEach(el, arts) {
                if (cJSON_IsObject(el)) {
                    cJSON* nm = cJSON_GetObjectItem(el, "name");
                    if (cJSON_IsString(nm) && nm->valuestring && nm->valuestring[0] != '\0') {
                        if (!joined.empty()) joined += "/";
                        joined += nm->valuestring;
                    }
                }
            }
            return joined;
        }
        return "";
    };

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
                if (val > 0.0f && val < 750.0f) return true;
            } else if (s_str.find("MB") != std::string::npos || s_str.find("mb") != std::string::npos) {
                if (val > 0.0f && val < 0.75f) return true;
            }
        }
        return false;
    };

    // 真实跟随 301/302 跳转并验证最终音频文件 >= 750KB（严拒 45 秒以下 VIP 试听与 /404 页面）
    enum class ProbeResult { kOk, kSmallPreview, kDead };
    auto probe_audio_url = [&](std::string& audio_url) -> ProbeResult {
        if (IsLocalLanUrl(audio_url)) return ProbeResult::kOk;
        std::string cur_url = audio_url;
        for (int hop = 0; hop < 4; ++hop) {
            auto probe = network->CreateHttp(4);
            if (!probe) return ProbeResult::kDead;
            probe->SetTimeout(2500);
            probe->SetHeader("User-Agent", "Mozilla/5.0");
            probe->SetHeader("Range", "bytes=750000-750003");
            if (auto opened = probe->Open("GET", cur_url); !opened) {
                probe->Close();
                return ProbeResult::kDead;
            }
            auto st = probe->GetStatusCode();
            if (!st) {
                probe->Close();
                return ProbeResult::kDead;
            }
            if (*st == 301 || *st == 302 || *st == 303 || *st == 307 || *st == 308) {
                std::string loc = GetLocationHeader(probe.get());
                probe->Close();
                if (loc.empty()) {
                    ESP_LOGW(TAG, "Audio redirect (%d) missing Location", *st);
                    return ProbeResult::kDead;
                }
                if (loc.rfind("//", 0) == 0) {
                    loc = "http:" + loc;
                }
                std::string low_loc = ToLowerAscii(loc);
                if (low_loc.find("/404") != std::string::npos ||
                    low_loc.find("error") != std::string::npos ||
                    IsUnsupportedAudioFormat(loc)) {
                    ESP_LOGW(TAG, "Audio redirect blocked: %s", loc.c_str());
                    return ProbeResult::kDead;
                }
                cur_url = loc;
                continue;
            }
            if (*st == 206) {
                probe->Close();
                audio_url = cur_url;
                return ProbeResult::kOk;
            }
            if (*st == 200) {
                size_t len = probe->GetBodyLength();
                if (len > 0 && len < 750000) {
                    probe->Close();
                    ESP_LOGI(TAG, "Rejected VIP preview (<750KB): %u bytes", (unsigned)len);
                    return ProbeResult::kSmallPreview;
                }
                char head_buf[16] = {0};
                auto r = probe->Read(head_buf, sizeof(head_buf));
                probe->Close();
                if (r && *r > 0) {
                    std::string head(head_buf, static_cast<size_t>(*r));
                    if (head.find("<!") != std::string::npos ||
                        head.find("<html") != std::string::npos ||
                        head.find("<HTML") != std::string::npos ||
                        head.find("{\"") != std::string::npos) {
                        ESP_LOGW(TAG, "Audio URL returned non-audio page");
                        return ProbeResult::kDead;
                    }
                }
                audio_url = cur_url;
                return ProbeResult::kOk;
            }
            if (*st == 416) {
                probe->Close();
                ESP_LOGI(TAG, "Rejected VIP preview (HTTP 416, <750KB)");
                return ProbeResult::kSmallPreview;
            }
            ESP_LOGW(TAG, "Audio URL rejected, HTTP status=%d", *st);
            probe->Close();
            return ProbeResult::kDead;
        }
        return ProbeResult::kDead;
    };

    auto is_unwanted_remix = [&](const std::string& title) -> bool {
        std::string low_req = ToLowerAscii(song_name + " " + artist);
        if (low_req.find("dj") != std::string::npos ||
            low_req.find("remix") != std::string::npos ||
            low_req.find("伴奏") != std::string::npos ||
            low_req.find("雷米克斯") != std::string::npos) {
            return false;
        }
        std::string low_t = ToLowerAscii(title);
        return low_t.find("dj") != std::string::npos ||
               low_t.find("remix") != std::string::npos ||
               low_t.find("伴奏") != std::string::npos ||
               low_t.find("雷米克斯") != std::string::npos;
    };

    // 兜底槽仅存放「完整时长但带 DJ/Remix」的候选，绝不存放 45 秒以下 VIP 试听
    std::string fallback_url;
    std::string fallback_title;
    std::string fallback_cover;
    std::string fallback_lrc;
    int64_t deadline_us = esp_timer_get_time() + 18000000; // 总搜歌上限 18 秒

    auto save_fallback = [&](const std::string& u, const std::string& t,
                             const std::string& c, const std::string& l) {
        if (fallback_url.empty()) {
            fallback_url = u;
            fallback_title = t;
            fallback_cover = c;
            fallback_lrc = l;
        }
    };

    // 网易云播客 / 免费广播剧两步解析（type=1009 搜电台 -> dj/program/byradio 取 mainSong.id -> outer/url 302 校验）
    auto is_podcast_keyword = [&]() -> bool {
        std::string low_kw = ToLowerAscii(keyword);
        return keyword.find("播客") != std::string::npos ||
               keyword.find("广播剧") != std::string::npos ||
               keyword.find("电台") != std::string::npos ||
               keyword.find("有声") != std::string::npos ||
               keyword.find("评书") != std::string::npos ||
               keyword.find("相声") != std::string::npos ||
               low_kw.find("podcast") != std::string::npos;
    };

    bool podcast_tried = false;
    auto try_netease_podcast = [&]() -> bool {
        if (podcast_tried || esp_timer_get_time() > deadline_us) return false;
        podcast_tried = true;

        std::vector<std::string> search_terms;
        search_terms.push_back(keyword);
        std::string stripped = keyword;
        static const char* const kNoiseWords[] = {"广播剧", "有声书", "播客", "电台", "有声"};
        for (const char* w : kNoiseWords) {
            size_t p = stripped.find(w);
            while (p != std::string::npos) {
                stripped.erase(p, std::strlen(w));
                p = stripped.find(w);
            }
        }
        while (!stripped.empty() && stripped.front() == ' ') stripped.erase(stripped.begin());
        while (!stripped.empty() && stripped.back() == ' ') stripped.pop_back();
        if (!stripped.empty() && stripped != keyword) {
            search_terms.push_back(stripped);
        }

        for (const auto& term : search_terms) {
            if (esp_timer_get_time() > deadline_us) break;
            std::string search_url = "http://music.163.com/api/search/get/web?s=" +
                                     UrlEncode(term) + "&type=1009&limit=4&offset=0";
            auto http = network->CreateHttp(4);
            if (!http) return false;
            http->SetTimeout(2500);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            http->SetHeader("Referer", "http://music.163.com/");
            if (auto opened = http->Open("GET", search_url); !opened) {
                http->Close();
                continue;
            }
            auto st = http->GetStatusCode();
            if (!st || *st != 200) {
                http->Close();
                continue;
            }
            std::string body = http->ReadAll();
            http->Close();

            cJSON* root = cJSON_Parse(body.c_str());
            if (!root) continue;
            cJSON* result = cJSON_GetObjectItem(root, "result");
            cJSON* radios = cJSON_IsObject(result) ? cJSON_GetObjectItem(result, "djRadios") : nullptr;
            if (!cJSON_IsArray(radios) || cJSON_GetArraySize(radios) == 0) {
                cJSON_Delete(root);
                continue;
            }

            int r_count = std::min(cJSON_GetArraySize(radios), 3);
            int ep_offset = (index > 1) ? (index - 1) : 0;

            for (int r = 0; r < r_count; ++r) {
                if (esp_timer_get_time() > deadline_us) break;
                cJSON* radio = cJSON_GetArrayItem(radios, r);
                if (!cJSON_IsObject(radio)) continue;
                cJSON* price_item = cJSON_GetObjectItem(radio, "price");
                if (cJSON_IsNumber(price_item) && price_item->valuedouble > 0) continue;

                std::string rid = extract_str(radio, "id");
                if (rid.empty()) continue;
                std::string rname = extract_str(radio, "name");

                std::string prog_url = "http://music.163.com/api/dj/program/byradio?radioId=" +
                                       UrlEncode(rid) + "&limit=3&offset=" +
                                       std::to_string(ep_offset) + "&asc=false";
                auto phttp = network->CreateHttp(4);
                if (!phttp) break;
                phttp->SetTimeout(2500);
                phttp->SetHeader("User-Agent", "Mozilla/5.0");
                phttp->SetHeader("Referer", "http://music.163.com/");
                if (auto popen = phttp->Open("GET", prog_url); !popen) {
                    phttp->Close();
                    continue;
                }
                auto pst = phttp->GetStatusCode();
                if (!pst || *pst != 200) {
                    phttp->Close();
                    continue;
                }
                std::string pbody = phttp->ReadAll();
                phttp->Close();

                cJSON* proot = cJSON_Parse(pbody.c_str());
                if (!proot) continue;
                cJSON* programs = cJSON_GetObjectItem(proot, "programs");
                if (cJSON_IsArray(programs)) {
                    int p_count = std::min(cJSON_GetArraySize(programs), 3);
                    for (int p = 0; p < p_count; ++p) {
                        if (esp_timer_get_time() > deadline_us) break;
                        cJSON* prog = cJSON_GetArrayItem(programs, p);
                        if (!cJSON_IsObject(prog)) continue;
                        cJSON* pfee = cJSON_GetObjectItem(prog, "programFeeType");
                        if (cJSON_IsNumber(pfee) && pfee->valueint > 0) continue;

                        cJSON* main_song = cJSON_GetObjectItem(prog, "mainSong");
                        if (!cJSON_IsObject(main_song)) continue;
                        cJSON* sfee = cJSON_GetObjectItem(main_song, "fee");
                        int fee = cJSON_IsNumber(sfee) ? sfee->valueint : 0;
                        if (fee == 1 || fee == 4) continue;

                        cJSON* dur_item = cJSON_GetObjectItem(prog, "duration");
                        if (!cJSON_IsNumber(dur_item)) dur_item = cJSON_GetObjectItem(main_song, "duration");
                        if (cJSON_IsNumber(dur_item) && dur_item->valuedouble > 0 && dur_item->valuedouble <= 45000.0) {
                            continue;
                        }

                        std::string sid = extract_str(main_song, "id");
                        if (sid.empty()) continue;
                        std::string candidate_url = "http://music.163.com/song/media/outer/url?id=" + sid + ".mp3";
                        ProbeResult pr = probe_audio_url(candidate_url);
                        if (pr != ProbeResult::kOk) continue;

                        std::string pname = extract_str(prog, "name");
                        std::string candidate_title = pname.empty() ? (rname.empty() ? song_name : rname) : pname;
                        if (!rname.empty() && candidate_title.find(rname) == std::string::npos) {
                            candidate_title += " - " + rname;
                        }

                        out_url = candidate_url;
                        out_title = candidate_title;
                        {
                            std::lock_guard<std::mutex> lock(g_meta_mtx);
                            g_current_cover_url.clear();
                            g_current_lrc_raw.clear();
                        }
                        cJSON_Delete(proot);
                        cJSON_Delete(root);
                        ESP_LOGI(TAG, "Matched NetEase podcast/radio: %s", candidate_title.c_str());
                        return true;
                    }
                }
                cJSON_Delete(proot);
            }
            cJSON_Delete(root);
        }
        return false;
    };
    const bool prefer_podcast = is_podcast_keyword();

    for (size_t i = 0; i < api_list.size(); ++i) {
        if (esp_timer_get_time() > deadline_us) break;
        const std::string& api_tpl = api_list[i];
        bool is_lan_api = IsLocalLanUrl(api_tpl);
        bool is_netease_direct = (api_tpl.find("music.163.com/api/search") != std::string::npos);
        bool is_gd_api = (api_tpl.find("types=search") != std::string::npos);

        // 局域网电脑源先做 0.35s 极速 /ping 探活：电脑关机或没开脚本立刻跳过，大头时间留给小智自搜
        if (is_lan_api) {
            size_t scheme_end = api_tpl.find("://");
            size_t path_pos = (scheme_end != std::string::npos)
                                  ? api_tpl.find('/', scheme_end + 3)
                                  : std::string::npos;
            std::string ping_url = (path_pos != std::string::npos)
                                       ? (api_tpl.substr(0, path_pos) + "/ping")
                                       : api_tpl;
            auto ping = network->CreateHttp(4);
            bool alive = false;
            if (ping) {
                ping->SetTimeout(350);
                if (auto opened = ping->Open("GET", ping_url); opened) {
                    auto st = ping->GetStatusCode();
                    if (st && *st > 0) alive = true;
                }
                ping->Close();
            }
            if (!alive) {
                ESP_LOGI(TAG, "LAN music server offline, skipping in <350ms");
                continue;
            }
        }

        if (prefer_podcast && !is_lan_api && !podcast_tried) {
            if (try_netease_podcast()) return true;
        }

        // ---- 分支 1：小智直连网易云官方公开 HTTP 搜索（不经第三方中转，无 TLS 握手耗时）----
        if (is_netease_direct) {
            std::string req_url = api_tpl;
            size_t pos = req_url.find("%s");
            if (pos != std::string::npos) {
                req_url.replace(pos, 2, UrlEncode(keyword));
            }
            auto http = network->CreateHttp(4);
            if (!http) continue;
            http->SetTimeout(2500);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            http->SetHeader("Referer", "http://music.163.com/");
            if (auto opened = http->Open("GET", req_url); !opened) {
                http->Close();
                continue;
            }
            auto st = http->GetStatusCode();
            if (!st || *st != 200) {
                http->Close();
                continue;
            }
            std::string body = http->ReadAll();
            http->Close();

            cJSON* root = cJSON_Parse(body.c_str());
            if (!root) continue;
            cJSON* result = cJSON_GetObjectItem(root, "result");
            cJSON* songs = cJSON_IsObject(result) ? cJSON_GetObjectItem(result, "songs") : nullptr;
            if (cJSON_IsArray(songs)) {
                int arr_sz = cJSON_GetArraySize(songs);
                int matched_free = 0;
                int need_idx = (index > 1) ? index : 1;
                for (int k = 0; k < arr_sz; ++k) {
                    if (esp_timer_get_time() > deadline_us) break;
                    cJSON* s = cJSON_GetArrayItem(songs, k);
                    if (!cJSON_IsObject(s)) continue;
                    // fee: 1=VIP, 4=付费专辑；直接跳过付费曲
                    cJSON* fee_item = cJSON_GetObjectItem(s, "fee");
                    int fee = cJSON_IsNumber(fee_item) ? fee_item->valueint : 0;
                    if (fee == 1 || fee == 4) continue;

                    // 过滤 45 秒以下的短音频/试听片段
                    cJSON* dur_item = cJSON_GetObjectItem(s, "duration");
                    if (cJSON_IsNumber(dur_item) && dur_item->valuedouble > 0 && dur_item->valuedouble <= 45000.0) {
                        continue;
                    }

                    std::string sid = extract_str(s, "id");
                    if (sid.empty()) continue;
                    std::string t_name = extract_str(s, "name");
                    std::string t_artist = extract_artist_field(s);
                    std::string candidate_title = t_name.empty() ? song_name
                                                                 : (t_artist.empty() ? t_name : (t_name + " - " + t_artist));

                    std::string candidate_url = "http://music.163.com/song/media/outer/url?id=" + sid + ".mp3";
                    std::string candidate_lrc = "http://music.163.com/api/song/lyric?id=" + sid + "&lv=1&kv=1&tv=-1";
                    // probe_audio_url 会跟随 302 拿到真实直链，并校验文件 >=750KB（非 45s 试听、非 /404）
                    ProbeResult pr = probe_audio_url(candidate_url);
                    if (pr != ProbeResult::kOk) continue;

                    if (index <= 1 && is_unwanted_remix(candidate_title)) {
                        save_fallback(candidate_url, candidate_title, "", candidate_lrc);
                        continue;
                    }

                    matched_free++;
                    if (matched_free < need_idx) continue;

                    out_url = candidate_url;
                    out_title = candidate_title;
                    {
                        std::lock_guard<std::mutex> lock(g_meta_mtx);
                        g_current_cover_url.clear();
                        g_current_lrc_raw = candidate_lrc;
                    }
                    cJSON_Delete(root);
                    return true;
                }
            }
            cJSON_Delete(root);
            continue;
        }

        // ---- 分支 2：GD 聚合两步源（酷我作为小智自搜第二位）----
        if (is_gd_api) {
            std::string req_url = api_tpl;
            size_t pos = req_url.find("%s");
            if (pos != std::string::npos) {
                req_url.replace(pos, 2, UrlEncode(keyword));
            }
            auto http = network->CreateHttp(4);
            if (!http) continue;
            http->SetTimeout(3500);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            if (auto opened = http->Open("GET", req_url); !opened) {
                http->Close();
                continue;
            }
            auto st = http->GetStatusCode();
            if (!st || *st != 200) {
                http->Close();
                continue;
            }
            std::string body = http->ReadAll();
            http->Close();

            cJSON* root = cJSON_Parse(body.c_str());
            if (!root) continue;
            if (cJSON_IsArray(root)) {
                int arr_sz = cJSON_GetArraySize(root);
                std::string base_url = api_tpl.substr(0, api_tpl.find('?'));
                std::string default_src = (api_tpl.find("source=netease") != std::string::npos) ? "netease" : "kuwo";
                int start_idx = (index > 1) ? (index - 1) : 0;
                int max_check = (index > 1) ? 1 : 2;
                for (int k = 0; k < max_check && (start_idx + k) < arr_sz; ++k) {
                    if (esp_timer_get_time() > deadline_us) break;
                    cJSON* item = cJSON_GetArrayItem(root, start_idx + k);
                    if (!cJSON_IsObject(item)) continue;
                    std::string track_id = extract_str(item, "id");
                    if (track_id.empty()) continue;
                    std::string src_name = extract_str(item, "source");
                    if (src_name.empty()) src_name = default_src;
                    std::string t_name = extract_str(item, "name");
                    std::string t_artist = extract_artist_field(item);
                    std::string candidate_title = t_name.empty() ? song_name
                                                                 : (t_artist.empty() ? t_name : (t_name + " - " + t_artist));
                    if (index <= 1 && is_unwanted_remix(candidate_title) && (start_idx + k + 1) < arr_sz && k == 0) {
                        continue;
                    }

                    std::string url_api = base_url + "?types=url&source=" + src_name +
                                          "&id=" + UrlEncode(track_id) + "&br=128";
                    auto uhttp = network->CreateHttp(4);
                    if (!uhttp) break;
                    uhttp->SetTimeout(3500);
                    uhttp->SetHeader("User-Agent", "Mozilla/5.0");
                    if (auto uopen = uhttp->Open("GET", url_api); !uopen) {
                        uhttp->Close();
                        continue;
                    }
                    auto ust = uhttp->GetStatusCode();
                    if (!ust || *ust != 200) {
                        uhttp->Close();
                        continue;
                    }
                    std::string ubody = uhttp->ReadAll();
                    uhttp->Close();

                    cJSON* uroot = cJSON_Parse(ubody.c_str());
                    if (!uroot) continue;
                    std::string candidate_url = extract_str(uroot, "url");
                    cJSON_Delete(uroot);

                    if (candidate_url.empty() || IsUnsupportedAudioFormat(candidate_url)) continue;
                    ProbeResult pr = probe_audio_url(candidate_url);
                    // 死链或 45 秒以下 VIP 试听一律直接丢弃，不入兜底
                    if (pr != ProbeResult::kOk) continue;

                    std::string lrc_id = extract_str(item, "lyric_id");
                    if (lrc_id.empty()) lrc_id = track_id;
                    std::string candidate_lrc = base_url + "?types=lyric&source=" + src_name +
                                                "&id=" + UrlEncode(lrc_id);

                    if (index <= 1 && is_unwanted_remix(candidate_title)) {
                        save_fallback(candidate_url, candidate_title, "", candidate_lrc);
                        continue;
                    }

                    out_url = candidate_url;
                    out_title = candidate_title;
                    {
                        std::lock_guard<std::mutex> lock(g_meta_mtx);
                        g_current_cover_url.clear();
                        g_current_lrc_raw = candidate_lrc;
                    }
                    cJSON_Delete(root);
                    return true;
                }
            }
            cJSON_Delete(root);
            continue;
        }

        // ---- 分支 3：一步直出源（局域网电脑服务端 / vkeys 网易云）----
        bool has_choose = (api_tpl.find("choose=1") != std::string::npos);
        int max_attempts = (!is_lan_api && has_choose && index <= 1) ? 3 : 1;

        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            if (esp_timer_get_time() > deadline_us) break;
            int cur_choose = (index > 1) ? index : (1 + attempt);

            std::string req_url = api_tpl;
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

            auto http = network->CreateHttp(4);
            if (!http) break;
            // 电脑端探活已过，给 2.5 秒（Python 内部限制 2.0 秒）；公网 vkeys 给 4.5 秒
            http->SetTimeout(is_lan_api ? 2500 : 4500);
            http->SetHeader("User-Agent", "Mozilla/5.0");
            if (auto opened = http->Open("GET", req_url); !opened) {
                http->Close();
                break;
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

            if (!candidate_url.empty() && !IsUnsupportedAudioFormat(candidate_url)) {
                // 公网源 45 秒以下试听一律直接丢弃，不入兜底
                if (!is_lan_api && is_preview_track(data)) {
                    cJSON_Delete(root);
                    continue;
                }

                std::string candidate_title = song_name;
                std::string api_title = extract_str(data, "song");
                if (api_title.empty()) api_title = extract_str(data, "name");
                if (api_title.empty()) api_title = extract_str(data, "title");
                std::string api_singer = extract_str(data, "singer");
                if (api_singer.empty()) api_singer = extract_artist_field(data);
                if (!api_title.empty()) {
                    candidate_title = api_singer.empty() ? api_title : (api_title + " - " + api_singer);
                }

                std::string candidate_cover = extract_str(data, "cover");
                if (candidate_cover.empty()) candidate_cover = extract_str(data, "pic");
                if (candidate_cover.empty()) candidate_cover = extract_str(data, "img");
                if (candidate_cover.empty()) candidate_cover = extract_str(root, "cover");
                candidate_cover = OptimizeCoverUrl(candidate_cover);

                std::string candidate_lrc = extract_str(data, "lrc");
                if (candidate_lrc.empty()) candidate_lrc = extract_str(data, "lyric");
                if (candidate_lrc.empty()) candidate_lrc = extract_str(data, "lyrics");
                if (candidate_lrc.empty()) candidate_lrc = extract_str(root, "lrc");
                if (candidate_lrc.empty()) candidate_lrc = extract_str(root, "lyric");

                if (!is_lan_api) {
                    ProbeResult pr = probe_audio_url(candidate_url);
                    if (pr != ProbeResult::kOk) {
                        cJSON_Delete(root);
                        continue;
                    }
                }

                if (index <= 1 && !is_lan_api && is_unwanted_remix(candidate_title)) {
                    save_fallback(candidate_url, candidate_title, candidate_cover, candidate_lrc);
                    cJSON_Delete(root);
                    continue;
                }

                out_url = candidate_url;
                out_title = candidate_title;
                {
                    std::lock_guard<std::mutex> lock(g_meta_mtx);
                    g_current_cover_url = candidate_cover;
                    g_current_lrc_raw = candidate_lrc;
                }
                cJSON_Delete(root);
                return true;
            }
            cJSON_Delete(root);
        }
    }

    if (!fallback_url.empty()) {
        out_url = fallback_url;
        out_title = fallback_title;
        {
            std::lock_guard<std::mutex> lock(g_meta_mtx);
            g_current_cover_url = fallback_cover;
            g_current_lrc_raw = fallback_lrc;
        }
        return true;
    }

    if (!podcast_tried && try_netease_podcast()) {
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
        if (favs.size() >= 20) favs.erase(favs.begin());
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
        paused_for_voice_.store(false);
        playing_.store(true);
        auto* params = new PlayTaskParams{false, true, false, "", "我的收藏夹"};
        if (CreatePinnedOrNormalTask(PlayTaskEntry, "music_play", 12288, params, 6, &task_handle_, 1) != pdPASS) {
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
            std::string ext = ToLowerAscii(name.substr(name.size() - 4));
            if (ext == ".mp3") {
                if (!list.empty()) list += "、";
                list += name;
            }
        }
    }
    closedir(dir);
    return list.empty() ? "SD 卡里还没有 MP3 歌曲，可通过局域网网页上传。" : ("SD 卡里的歌曲有：" + list);
}

std::string MusicPlayer::PlayLocal(const std::string& filename, bool loop) {
    if (!SdNovelManager::GetInstance().InitSdCard()) {
        return "未检测到 SD 卡，无法播放本地歌曲。";
    }
    std::string target_name = filename;
    std::string path = "/sdcard/" + target_name;
    FILE* test_fp = fopen(path.c_str(), "rb");
    if (!test_fp) {
        // 兼容未带 .mp3 后缀或仅传歌名关键词
        std::string matched = FindLocalSdSongFast(StripMp3Suffix(filename), "");
        if (!matched.empty()) {
            target_name = matched;
            path = "/sdcard/" + target_name;
            test_fp = fopen(path.c_str(), "rb");
        }
    }
    if (!test_fp) return "在 SD 卡里找不到文件：" + filename;
    fclose(test_fp);

    Stop();

    std::string local_cover;
    std::string local_lrc;
    FindLocalMediaSidecars(path, local_cover, local_lrc);
    {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        g_current_cover_url = local_cover;
        g_current_lrc_raw = local_lrc;
        g_current_lyrics.clear();
        g_current_has_cover.store(false);
    }

    stop_requested_.store(false);
    paused_for_voice_.store(false);
    has_lyrics_.store(false);
    playing_.store(true);

    auto* params = new PlayTaskParams{true, false, loop, path, target_name};
    if (CreatePinnedOrNormalTask(PlayTaskEntry, "music_play", 12288, params, 6, &task_handle_, 1) != pdPASS) {
        delete params;
        playing_.store(false);
        return "启动本地播放器失败（内存不足）。";
    }
    std::string clean_name = StripMp3Suffix(target_name);
    return loop ? ("好的，马上开始单曲循环本地歌曲：" + clean_name)
                : ("好的，马上播放本地歌曲：" + clean_name);
}

std::string MusicPlayer::PlayOnline(const std::string& song_name, const std::string& artist,
                                    int index, bool loop) {
    if (index <= 1) {
        std::string sd_file = FindLocalSdSongFast(song_name, artist);
        if (!sd_file.empty()) {
            ESP_LOGI(TAG, "Matched local SD song: %s (loop=%d)", sd_file.c_str(), loop ? 1 : 0);
            return PlayLocal(sd_file, loop);
        }
    }

    std::string mp3_url;
    std::string title;
    if (!ResolveOnlineUrl(song_name, artist, index, mp3_url, title)) {
        return "所有音源均未找到《" + song_name + "》的可用链接。";
    }

    {
        std::lock_guard<std::mutex> lock(meta_mtx_);
        current_song_ = {song_name, artist, index};
    }

    Stop();
    stop_requested_.store(false);
    paused_for_voice_.store(false);
    playing_.store(true);

    auto* params = new PlayTaskParams{false, false, loop, mp3_url, title};
    if (CreatePinnedOrNormalTask(PlayTaskEntry, "music_play", 12288, params, 6, &task_handle_, 1) != pdPASS) {
        delete params;
        playing_.store(false);
        return "启动音乐播放任务失败。";
    }
    return loop ? ("好的，即将为您单曲循环：" + title)
                : ("好的，即将为您播放：" + title);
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
    bool is_alarm = (params.is_local && AlarmManager::GetInstance().IsRinging());

    if (!is_alarm) {
        bool saw_speaking = false;
        for (int i = 0; i < 70 && !stop_requested_.load(); ++i) {
            auto st = Application::GetInstance().GetDeviceState();
            if (st == kDeviceStateSpeaking) {
                saw_speaking = true;
                break;
            }
            if (st == kDeviceStateIdle && i > 10) break;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (saw_speaking) {
            for (int i = 0; i < 150 && !stop_requested_.load(); ++i) {
                if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            vTaskDelay(pdMS_TO_TICKS(600));
        }
        if (stop_requested_.load()) return;

        Application::GetInstance().CloseAudioChannel();
        for (int i = 0; i < 30 && !stop_requested_.load(); ++i) {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) break;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (stop_requested_.load()) return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    auto prepare_track_ui = [&](const std::string& title, bool single_loop) {
        std::string cover_url;
        std::string lrc_raw;
        {
            std::lock_guard<std::mutex> lock(g_meta_mtx);
            cover_url = g_current_cover_url;
            lrc_raw = g_current_lrc_raw;
        }
        std::vector<LyricLine> parsed = ParseLrc(FetchLrcText(lrc_raw));
        {
            std::lock_guard<std::mutex> lock(g_meta_mtx);
            g_current_lyrics = parsed;
        }
        bool has_lrc = !parsed.empty();
        has_lyrics_.store(has_lrc);

        uint32_t epoch = g_track_epoch.fetch_add(1) + 1;
        bool has_cover = ShowSongCoverIfAvailable(cover_url, epoch);
        g_current_has_cover.store(has_cover);
        std::string ui_msg = BuildMusicDisplayText(title, parsed, -1, single_loop);
        Application::GetInstance().Schedule([ui_msg, has_cover, epoch]() {
            if (g_track_epoch.load() != epoch) return;
            auto display = Board::GetInstance().GetDisplay();
            if (display) {
#ifdef HAVE_LVGL
                if (!has_cover) {
                    display->SetPreviewImage(nullptr);
                }
#endif
                display->SetChatMessage("assistant", ui_msg.c_str());
                if (!has_cover) {
                    display->SetEmotion("happy");
                }
            }
        });
    };

    if (params.is_fav_loop) {
        auto favs = LoadFavorites();
        struct CachedTrack {
            bool is_local = false;
            std::string url;
            std::string title;
            std::string cover;
            std::string lrc;
        };
        std::vector<CachedTrack> cache(favs.size());

        size_t idx = 0;
        int fail_streak = 0;
        int max_fails = std::max<int>(5, static_cast<int>(favs.size()) * 2);
        while (!stop_requested_.load() && !favs.empty()) {
            size_t slot = idx % favs.size();
            const auto& f = favs[slot];
            bool have_track = false;

            if (!cache[slot].url.empty()) {
                {
                    std::lock_guard<std::mutex> lock(g_meta_mtx);
                    g_current_cover_url = cache[slot].cover;
                    g_current_lrc_raw = cache[slot].lrc;
                }
                have_track = true;
            } else {
                std::string sd_file = (f.index <= 1) ? FindLocalSdSongFast(f.song, f.artist) : "";
                if (!sd_file.empty()) {
                    cache[slot].is_local = true;
                    cache[slot].url = "/sdcard/" + sd_file;
                    cache[slot].title = sd_file;
                    FindLocalMediaSidecars(cache[slot].url, cache[slot].cover, cache[slot].lrc);
                    {
                        std::lock_guard<std::mutex> lock(g_meta_mtx);
                        g_current_cover_url = cache[slot].cover;
                        g_current_lrc_raw = cache[slot].lrc;
                    }
                    have_track = true;
                } else {
                    std::string url, title;
                    if (ResolveOnlineUrl(f.song, f.artist, f.index, url, title)) {
                        cache[slot].is_local = false;
                        cache[slot].url = url;
                        cache[slot].title = title;
                        {
                            std::lock_guard<std::mutex> lock(g_meta_mtx);
                            cache[slot].cover = g_current_cover_url;
                            cache[slot].lrc = g_current_lrc_raw;
                        }
                        have_track = true;
                    }
                }
            }

            if (have_track) {
                {
                    std::lock_guard<std::mutex> lock(meta_mtx_);
                    current_song_ = f;
                }
                prepare_track_ui(cache[slot].title, false);
                bool played_ok = StreamAndDecode(cache[slot].is_local, cache[slot].url, cache[slot].title, false);
                if (played_ok) {
                    fail_streak = 0;
                    if (!stop_requested_.load()) vTaskDelay(pdMS_TO_TICKS(300));
                    idx++;
                } else if (!stop_requested_.load()) {
                    cache[slot] = {};
                    if (++fail_streak >= max_fails) break;
                    vTaskDelay(pdMS_TO_TICKS(1500));
                    if (favs.size() > 1) idx++;
                }
            } else {
                if (++fail_streak >= max_fails) break;
                vTaskDelay(pdMS_TO_TICKS(2000));
                idx++;
            }
        }
    } else if (params.is_single_loop && !is_alarm) {
        std::string cur_target = params.target;
        std::string cur_title = params.title;
        prepare_track_ui(cur_title, true);

        int fail_streak = 0;
        while (!stop_requested_.load()) {
            bool played_ok = StreamAndDecode(params.is_local, cur_target, cur_title, true);
            if (stop_requested_.load()) break;
            if (played_ok) {
                fail_streak = 0;
                ESP_LOGI(TAG, "Single-track loop restarting: %s", cur_title.c_str());
                vTaskDelay(pdMS_TO_TICKS(250));
            } else {
                if (++fail_streak >= 3) break;
                // 在线链接若长时间循环后过期，自动重新解析直链
                if (!params.is_local) {
                    FavoriteSong snap;
                    {
                        std::lock_guard<std::mutex> lock(meta_mtx_);
                        snap = current_song_;
                    }
                    if (!snap.song.empty()) {
                        std::string new_url, new_title;
                        if (ResolveOnlineUrl(snap.song, snap.artist, snap.index, new_url, new_title)) {
                            cur_target = new_url;
                            if (!new_title.empty()) cur_title = new_title;
                        }
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    } else {
        if (!is_alarm) {
            prepare_track_ui(params.title, false);
        }
        StreamAndDecode(params.is_local, params.target, params.title, false);
    }

    has_lyrics_.store(false);

    if (!is_alarm) {
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        }
        uint32_t end_epoch = g_track_epoch.fetch_add(1) + 1;
        Application::GetInstance().Schedule([end_epoch]() {
            if (g_track_epoch.load() != end_epoch) return;
            auto display = Board::GetInstance().GetDisplay();
            if (display) {
#ifdef HAVE_LVGL
                display->SetPreviewImage(nullptr);
#endif
                if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                    display->SetChatMessage("assistant", "");
                    display->SetEmotion("neutral");
                }
            }
        });
    }
}

bool MusicPlayer::StreamAndDecode(bool is_local, const std::string& target,
                                  const std::string& title, bool is_single_loop) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return false;

    PsramRingBuffer rb;
    if (!rb.Init()) return false;

    void* dec_handle = nullptr;
    if (esp_mp3_dec_open(nullptr, 0, &dec_handle) != ESP_AUDIO_ERR_OK || !dec_handle) {
        rb.Free();
        return false;
    }

    std::atomic<bool> dl_stop{false};
    std::atomic<bool> dl_pause{false};
    std::atomic<bool> dl_done{false};
    auto* dl_args = new DownloadTaskArgs{&rb, &dl_stop, &dl_pause, &dl_done, is_local, target};
    // 下载/SD 读取放到 Core 0 优先级 3，解码与 I2S 输出独享 Core 1 优先级 6，彻底消除中途卡顿
    if (CreatePinnedOrNormalTask(DownloadTaskEntry, "music_dl", 8192, dl_args, 3, nullptr, 0) != pdPASS) {
        delete dl_args;
        esp_mp3_dec_close(dec_handle);
        rb.Free();
        return false;
    }

    for (int i = 0; i < 500 && !stop_requested_.load(); ++i) {
        if (rb.Available() >= 65536 || rb.IsEof()) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    std::vector<LyricLine> lyrics;
    {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        lyrics = g_current_lyrics;
    }
    uint64_t played_frames = 0;
    int last_lrc_idx = -1;

    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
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

    static const char* const kMusicEmotions[] = {
        "relaxed", "loving", "winking", "cool", "laughing", "happy"
    };
    constexpr size_t kMusicEmotionCount = sizeof(kMusicEmotions) / sizeof(kMusicEmotions[0]);
    size_t cur_emo_idx = 0;
    int64_t last_emo_switch_us = esp_timer_get_time();
    bool animate_music_emoji = (!g_current_has_cover.load() &&
                                !AlarmManager::GetInstance().IsRinging());

    while (!stop_requested_.load()) {
        auto dev_state = Application::GetInstance().GetDeviceState();
        if (paused_for_voice_.load() || dev_state != kDeviceStateIdle) {
            dl_pause.store(true);
            if (dev_state != kDeviceStateSpeaking) {
                std::vector<int16_t> silence(512, 0);
                codec->OutputData(silence);
            }
            ESP_LOGI(TAG, "Voice active, pausing music for seamless resume...");

            int idle_streak = 0;
            while (!stop_requested_.load()) {
                vTaskDelay(pdMS_TO_TICKS(100));
                auto st = Application::GetInstance().GetDeviceState();
                bool grace_over = (esp_timer_get_time() - pause_start_us_.load()) > 1500000;
                if (st == kDeviceStateIdle && grace_over) {
                    if (++idle_streak >= 15) break;
                } else {
                    idle_streak = 0;
                }
            }
            paused_for_voice_.store(false);
            dl_pause.store(false);
            if (stop_requested_.load()) break;

            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            codec->EnableOutput(true);
            if (!AlarmManager::GetInstance().IsRinging()) {
                std::string ui_msg = BuildMusicDisplayText(title, lyrics, last_lrc_idx, is_single_loop);
                uint32_t cur_epoch = g_track_epoch.load();
                bool has_cover_now = g_current_has_cover.load();
                Application::GetInstance().Schedule([ui_msg, cur_epoch, has_cover_now]() {
                    if (!MusicPlayer::GetInstance().IsPlaying() ||
                        g_track_epoch.load() != cur_epoch ||
                        Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                        return;
                    }
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) {
                        display->SetChatMessage("assistant", ui_msg.c_str());
                        if (!has_cover_now) display->SetEmotion("happy");
                    }
                });
            }
            last_emo_switch_us = esp_timer_get_time();
            continue;
        }

        bool eof = rb.IsEof();
        if ((need_more_data || buf_len < in_buf.size() / 2) && buf_len < in_buf.size()) {
            size_t got = rb.Read(in_buf.data() + buf_len, in_buf.size() - buf_len);
            if (got > 0) {
                buf_len += got;
                need_more_data = false;
            } else if (!eof) {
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

        if (ret != ESP_AUDIO_ERR_OK || out_frame.decoded_size == 0 || out_frame.decoded_size > out_buf.size()) {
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

        if (paused_for_voice_.load() || Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
            continue;
        }

        if (!codec->output_enabled()) codec->EnableOutput(true);
        codec->OutputData(resampled_pcm);
        played_frames += dst_frames;

        if (animate_music_emoji && !Application::GetInstance().IsScreenOff()) {
            int64_t now_us = esp_timer_get_time();
            if ((now_us - last_emo_switch_us) >= 12000000) {
                last_emo_switch_us = now_us;
                const char* emo = kMusicEmotions[cur_emo_idx % kMusicEmotionCount];
                cur_emo_idx++;
                uint32_t cur_epoch = g_track_epoch.load();
                Application::GetInstance().Schedule([emo, cur_epoch]() {
                    if (!MusicPlayer::GetInstance().IsPlaying() ||
                        g_track_epoch.load() != cur_epoch ||
                        Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                        return;
                    }
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) display->SetEmotion(emo);
                });
            }
        }

        if (!lyrics.empty() && !AlarmManager::GetInstance().IsRinging()) {
            uint64_t played_ms = (played_frames * 1000ULL) / static_cast<uint64_t>(dst_rate);
            int cur_idx = last_lrc_idx;
            while (cur_idx + 1 < static_cast<int>(lyrics.size()) &&
                   played_ms >= lyrics[static_cast<size_t>(cur_idx + 1)].time_ms) {
                cur_idx++;
            }
            if (cur_idx >= 0 && cur_idx != last_lrc_idx) {
                last_lrc_idx = cur_idx;
                std::string ui_msg = BuildMusicDisplayText(title, lyrics, cur_idx, is_single_loop);
                uint32_t cur_epoch = g_track_epoch.load();
                Application::GetInstance().Schedule([ui_msg, cur_epoch]() {
                    if (!MusicPlayer::GetInstance().IsPlaying() ||
                        g_track_epoch.load() != cur_epoch ||
                        Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                        return;
                    }
                    auto display = Board::GetInstance().GetDisplay();
                    if (display) display->SetChatMessage("assistant", ui_msg.c_str());
                });
            }
        }
    }

    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
        std::vector<int16_t> silence(1024, 0);
        codec->OutputData(silence);
    }

    dl_stop.store(true);
    dl_pause.store(false);
    while (!dl_done.load()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_mp3_dec_close(dec_handle);
    rb.Free();
    ESP_LOGI(TAG, "Playback finished: %s", title.c_str());
    return played_frames > 0;
}
