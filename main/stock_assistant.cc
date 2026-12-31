#include "stock_assistant.h"
#include "alarm_manager.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "music_player.h"
#include "settings.h"
#ifdef HAVE_LVGL
#include "lvgl_image.h"
#endif

#include "esp_mp3_dec.h"
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

static const char* TAG = "StockAssist";
static const char* DEFAULT_STOCK_SERVER = "http://192.168.1.3:8080";
static constexpr size_t MAX_CARD_BYTES = 120 * 1024;   // 240x320 深色 PNG 卡片上限 120KB（存 PSRAM）
static constexpr size_t MAX_ALERT_MP3_BYTES = 384 * 1024;  // 预警语音 MP3 上限 384KB（存 PSRAM）
static constexpr int DEFAULT_CARD_CLEAR_SEC = 60;      // 卡片默认显示 60 秒后自动收起

namespace {

std::atomic<uint32_t> g_card_epoch{0};
std::atomic<bool> g_card_active{false};
std::atomic<bool> g_card_has_banner{false};
std::mutex g_timer_mtx;
esp_timer_handle_t g_clear_timer = nullptr;
std::atomic<uint32_t> g_clear_timer_epoch{0};

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        start++;
    }
    return s.substr(start);
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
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

std::string ExtractStr(cJSON* obj, const char* key) {
    if (!obj) return "";
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(item) && item->valuestring) return std::string(item->valuestring);
    if (cJSON_IsNumber(item)) return std::to_string(static_cast<long long>(item->valuedouble));
    return "";
}

bool ExtractBool(cJSON* obj, const char* key) {
    if (!obj) return false;
    cJSON* item = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsBool(item)) return cJSON_IsTrue(item);
    if (cJSON_IsNumber(item)) return item->valueint != 0;
    return false;
}

template <typename BoardT>
void WakeScreenIfAvailableImpl(BoardT& board) {
    if constexpr (requires { board.GetBacklight()->RestoreBrightness(); }) {
        if (auto* bl = board.GetBacklight()) {
            bl->RestoreBrightness();
        }
    }
}

void WakeScreenIfAvailable() {
    WakeScreenIfAvailableImpl(Board::GetInstance());
}

// 通用二进制下载（兼容 Content-Length 已知与 Transfer-Encoding: chunked 两种响应），优先使用 PSRAM
char* DownloadToPsram(const std::string& url, size_t max_bytes, int timeout_ms, size_t& out_len) {
    out_len = 0;
    if (url.empty()) return nullptr;
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return nullptr;

    auto http = network->CreateHttp(4);
    if (!http) return nullptr;
    http->SetTimeout(timeout_ms);
    http->SetHeader("User-Agent", "XiaozhiStock/1.0");
    if (auto opened = http->Open("GET", url); !opened) {
        http->Close();
        return nullptr;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "GET %s failed, status=%d", url.c_str(), status ? *status : -1);
        http->Close();
        return nullptr;
    }

    size_t content_len = http->GetBodyLength();
    if (content_len > max_bytes) {
        ESP_LOGW(TAG, "Payload too large: %u bytes (max %u)",
                 static_cast<unsigned>(content_len), static_cast<unsigned>(max_bytes));
        http->Close();
        return nullptr;
    }

    char* raw_buf = nullptr;
    size_t total_read = 0;

    if (content_len > 0) {
        raw_buf = static_cast<char*>(heap_caps_malloc(content_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!raw_buf) {
            raw_buf = static_cast<char*>(heap_caps_malloc(content_len, MALLOC_CAP_8BIT));
        }
        if (!raw_buf) {
            ESP_LOGW(TAG, "Alloc failed for %u bytes", static_cast<unsigned>(content_len));
            http->Close();
            return nullptr;
        }
        while (total_read < content_len) {
            auto r = http->Read(raw_buf + total_read, content_len - total_read);
            if (!r || *r <= 0) break;
            total_read += static_cast<size_t>(*r);
        }
    } else {
        // 兼容 Flask / FastAPI 流式 chunked 输出（无 Content-Length 头）
        std::vector<char> chunk_buf;
        chunk_buf.reserve(16384);
        std::vector<char> tmp(2048);
        while (chunk_buf.size() < max_bytes) {
            size_t remain = max_bytes - chunk_buf.size();
            size_t to_read = std::min(tmp.size(), remain);
            auto r = http->Read(tmp.data(), to_read);
            if (!r || *r <= 0) break;
            chunk_buf.insert(chunk_buf.end(), tmp.data(), tmp.data() + static_cast<size_t>(*r));
        }
        total_read = chunk_buf.size();
        if (total_read > 0) {
            raw_buf = static_cast<char*>(heap_caps_malloc(total_read, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!raw_buf) {
                raw_buf = static_cast<char*>(heap_caps_malloc(total_read, MALLOC_CAP_8BIT));
            }
            if (!raw_buf) {
                http->Close();
                return nullptr;
            }
            std::memcpy(raw_buf, chunk_buf.data(), total_read);
        }
    }
    http->Close();

    if (total_read == 0) {
        if (raw_buf) heap_caps_free(raw_buf);
        return nullptr;
    }
    out_len = total_read;
    return raw_buf;
}

bool ValidateCardFormat(const char* raw_buf, size_t len) {
    if (!raw_buf || len < 8) return false;
    const auto* b = reinterpret_cast<const uint8_t*>(raw_buf);
    if (b[0] == 0x89 && b[1] == 0x50 && b[2] == 0x4E && b[3] == 0x47) {
        return true;  // PNG
    }
    if (b[0] == 0xFF && b[1] == 0xD8) {
        // 仅允许非渐进式 JPG
        for (size_t i = 2; i + 1 < len; ++i) {
            if (b[i] == 0xFF && b[i + 1] == 0xC2) return false;
        }
        return true;
    }
    return false;
}

bool DisplayCardFromUrl(const std::string& card_url,
                        uint32_t epoch,
                        const std::string& banner_text,
                        const char* emotion,
                        bool wake_screen) {
#ifdef HAVE_LVGL
    if (card_url.empty()) return false;
    size_t img_len = 0;
    char* raw_buf = DownloadToPsram(card_url, MAX_CARD_BYTES, 3000, img_len);
    if (!raw_buf) return false;

    if (g_card_epoch.load() != epoch || !ValidateCardFormat(raw_buf, img_len)) {
        heap_caps_free(raw_buf);
        return false;
    }

    auto image = std::make_unique<LvglAllocatedImage>(raw_buf, img_len);
    if (!image->IsValid()) {
        return false;
    }
    LvglImage* ptr = image.release();
    bool has_banner = !banner_text.empty();
    g_card_active.store(true);
    g_card_has_banner.store(has_banner);

    Application::GetInstance().Schedule([ptr, epoch, banner_text, emotion, wake_screen]() {
        std::unique_ptr<LvglImage> img(ptr);
        if (g_card_epoch.load() != epoch) return;
        if (wake_screen) {
            WakeScreenIfAvailable();
        }
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
            display->SetPreviewImage(std::move(img));
            if (!banner_text.empty()) {
                display->SetChatMessage("assistant", banner_text.c_str());
            }
            if (emotion && emotion[0] != '\0') {
                display->SetEmotion(emotion);
            }
        }
    });
    return true;
#else
    (void)card_url;
    (void)epoch;
    (void)banner_text;
    (void)emotion;
    (void)wake_screen;
    return false;
#endif
}

bool PlayMp3FromPsram(const uint8_t* data, size_t data_len) {
    if (!data || data_len == 0) return false;
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return false;

    void* dec_handle = nullptr;
    if (esp_mp3_dec_open(nullptr, 0, &dec_handle) != ESP_AUDIO_ERR_OK || !dec_handle) {
        ESP_LOGW(TAG, "Failed to open mp3 decoder for stock alert");
        return false;
    }

    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    codec->EnableOutput(true);
    const int dst_rate = codec->output_sample_rate() > 0 ? codec->output_sample_rate() : 24000;
    const int dst_ch = codec->output_channels() > 0 ? codec->output_channels() : 1;

    std::vector<uint8_t> in_buf(4096);
    std::vector<uint8_t> out_buf(8192);
    std::vector<int16_t> mono_pcm;
    std::vector<int16_t> resampled_pcm;

    size_t read_pos = 0;
    size_t buf_len = 0;
    esp_audio_dec_info_t dec_info = {};
    uint64_t played_frames = 0;

    while (read_pos < data_len || buf_len > 0) {
        if (AlarmManager::GetInstance().IsRinging()) break;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) break;

        if (buf_len < in_buf.size() / 2 && read_pos < data_len) {
            size_t copy_n = std::min(in_buf.size() - buf_len, data_len - read_pos);
            std::memcpy(in_buf.data() + buf_len, data + read_pos, copy_n);
            buf_len += copy_n;
            read_pos += copy_n;
        }
        if (buf_len == 0) break;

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
            if (ret == ESP_AUDIO_ERR_DATA_LACK && read_pos < data_len && buf_len < in_buf.size()) {
                size_t copy_n = std::min(in_buf.size() - buf_len, data_len - read_pos);
                std::memcpy(in_buf.data() + buf_len, data + read_pos, copy_n);
                buf_len += copy_n;
                read_pos += copy_n;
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
            if (read_pos >= data_len && buf_len == 0) break;
            continue;
        }

        const int src_rate = dec_info.sample_rate > 0 ? static_cast<int>(dec_info.sample_rate) : 24000;
        const int src_ch = dec_info.channel > 0 ? static_cast<int>(dec_info.channel) : 1;
        const auto* pcm_in = reinterpret_cast<const int16_t*>(out_buf.data());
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

        if (!codec->output_enabled()) codec->EnableOutput(true);
        codec->OutputData(resampled_pcm);
        played_frames += dst_frames;
    }

    // 排空尾音，防止最后半个字被掐断
    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
        std::vector<int16_t> silence(2048, 0);
        codec->OutputData(silence);
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    esp_mp3_dec_close(dec_handle);
    if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle &&
        !MusicPlayer::GetInstance().IsPlaying()) {
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    }
    return played_frames > 0;
}

void ClearTimerCallback(void* /*arg*/) {
    uint32_t expected_epoch = g_clear_timer_epoch.load();
    if (g_card_epoch.load() != expected_epoch) return;
    if (MusicPlayer::GetInstance().IsPlaying() || AlarmManager::GetInstance().IsRinging()) return;

    bool clear_banner = g_card_has_banner.load();
    g_card_active.store(false);
    g_card_has_banner.store(false);

    Application::GetInstance().Schedule([expected_epoch, clear_banner]() {
        if (g_card_epoch.load() != expected_epoch) return;
        if (MusicPlayer::GetInstance().IsPlaying() || AlarmManager::GetInstance().IsRinging()) return;
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
#ifdef HAVE_LVGL
            display->SetPreviewImage(nullptr);
#endif
            if (clear_banner && Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                display->SetChatMessage("assistant", "");
                display->SetEmotion("neutral");
            }
        }
    });
}

void ScheduleClearTimer(uint32_t epoch, int delay_sec) {
    if (delay_sec <= 0) return;
    g_clear_timer_epoch.store(epoch);
    std::lock_guard<std::mutex> lock(g_timer_mtx);
    if (!g_clear_timer) {
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = &ClearTimerCallback;
        timer_args.name = "stock_card_clr";
        esp_timer_create(&timer_args, &g_clear_timer);
    }
    if (g_clear_timer) {
        esp_timer_stop(g_clear_timer);
        esp_timer_start_once(g_clear_timer, static_cast<uint64_t>(delay_sec) * 1000000ULL);
    }
}

struct CardFetchArgs {
    std::string card_url;
    uint32_t epoch;
    int clear_sec;
};

void CardFetchTaskEntry(void* arg) {
    auto* args = static_cast<CardFetchArgs*>(arg);
    bool shown = DisplayCardFromUrl(args->card_url, args->epoch, "", "", false);
    if (shown && args->clear_sec > 0 && g_card_epoch.load() == args->epoch) {
        ScheduleClearTimer(args->epoch, args->clear_sec);
    }
    delete args;
    vTaskDelete(nullptr);
}

struct PushAlertArgs {
    std::string title;
    std::string tts_text;
    std::string level;
    std::string card_url;
    std::string audio_url;
    std::atomic<bool>* busy_flag;
};

void PushAlertTaskEntry(void* arg) {
    auto* args = static_cast<PushAlertArgs*>(arg);

    // 若用户正在说话或播报中，最多等待 8 秒等空闲后再弹窗播报
    for (int i = 0; i < 80; ++i) {
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    uint32_t epoch = g_card_epoch.fetch_add(1) + 1;
    std::string banner;
    if (!args->title.empty()) {
        banner = args->title;
    } else if (!args->tts_text.empty()) {
        banner = args->tts_text;
    }
    if (!args->level.empty()) {
        banner = "[" + args->level + "] " + banner;
    }

    const char* emo = "happy";
    std::string low_lvl = ToLowerAscii(args->level);
    if (low_lvl == "p0" || low_lvl == "warn" || low_lvl == "sell") {
        emo = "cool";
    } else if (low_lvl == "test") {
        emo = "relaxed";
    }

    // 1. 亮屏 + 弹 PNG 预警卡（若无 card_url，则至少显示文字提醒条）
    bool card_shown = false;
    if (!args->card_url.empty()) {
        card_shown = DisplayCardFromUrl(args->card_url, epoch, banner, emo, true);
    }
    if (!card_shown && !banner.empty()) {
        g_card_active.store(true);
        g_card_has_banner.store(true);
        Application::GetInstance().Schedule([epoch, banner, emo]() {
            if (g_card_epoch.load() != epoch) return;
            WakeScreenIfAvailable();
            auto display = Board::GetInstance().GetDisplay();
            if (display) {
                display->SetChatMessage("assistant", banner.c_str());
                display->SetEmotion(emo);
            }
        });
    }

    // 2. 若带 audio_url 且闹钟未在响、当前空闲，则播报 MP3 预警语音
    if (!args->audio_url.empty() && !AlarmManager::GetInstance().IsRinging()) {
        if (MusicPlayer::GetInstance().IsPlaying()) {
            MusicPlayer::GetInstance().Stop();
        }
        size_t mp3_len = 0;
        char* mp3_buf = DownloadToPsram(args->audio_url, MAX_ALERT_MP3_BYTES, 4000, mp3_len);
        if (mp3_buf && mp3_len > 0) {
            PlayMp3FromPsram(reinterpret_cast<const uint8_t*>(mp3_buf), mp3_len);
        }
        if (mp3_buf) {
            heap_caps_free(mp3_buf);
        }
    }

    // 3. 播报完毕后再倒计时 60 秒自动收起卡片
    if (g_card_epoch.load() == epoch) {
        ScheduleClearTimer(epoch, DEFAULT_CARD_CLEAR_SEC);
    }

    args->busy_flag->store(false);
    delete args;
    vTaskDelete(nullptr);
}

}  // namespace

std::string StockAssistant::NormalizeUrl(const std::string& raw) {
    std::string url = Trim(raw);
    if (url.empty()) return "";
    if (url.find("://") == std::string::npos) {
        url = "http://" + url;
    }
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

std::string StockAssistant::ResolveMediaUrl(const std::string& base_url, const std::string& raw_url) {
    std::string u = Trim(raw_url);
    if (u.empty()) return "";
    if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
        return u;
    }
    if (!u.empty() && u.front() == '/') {
        return base_url + u;
    }
    return base_url + "/" + u;
}

std::string StockAssistant::GetServerUrl() {
    Settings settings("stock", false);
    std::string url = NormalizeUrl(settings.GetString("srv_url"));
    return url.empty() ? std::string(DEFAULT_STOCK_SERVER) : url;
}

void StockAssistant::SetServerUrl(const std::string& url) {
    Settings settings("stock", true);
    std::string norm = NormalizeUrl(url);
    if (norm.empty()) {
        settings.EraseKey("srv_url");
    } else {
        settings.SetString("srv_url", norm);
    }
}

bool StockAssistant::IsTestMuted() {
    Settings settings("stock", false);
    return settings.GetString("mute_tst") == "1";
}

void StockAssistant::SetTestMuted(bool muted) {
    Settings settings("stock", true);
    settings.SetString("mute_tst", muted ? "1" : "0");
}

bool StockAssistant::CheckServerOnline(const std::string& base_url) {
    std::string target = base_url.empty() ? GetServerUrl() : NormalizeUrl(base_url);
    if (target.empty()) return false;
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return false;

    auto ping = network->CreateHttp(4);
    if (!ping) return false;
    ping->SetTimeout(350);
    bool alive = false;
    if (auto opened = ping->Open("GET", target + "/ping"); opened) {
        auto st = ping->GetStatusCode();
        // 只要端口有响应（含 404），即说明电脑端服务已在线
        if (st && *st > 0) alive = true;
    }
    ping->Close();
    return alive;
}

void StockAssistant::CancelClearTimer() {
    std::lock_guard<std::mutex> lock(g_timer_mtx);
    if (g_clear_timer) {
        esp_timer_stop(g_clear_timer);
    }
}

void StockAssistant::StartClearTimer(uint32_t epoch, int delay_sec) {
    ScheduleClearTimer(epoch, delay_sec);
}

void StockAssistant::ScheduleCardFetch(const std::string& card_url, int auto_clear_sec) {
    if (card_url.empty()) return;
    CancelClearTimer();
    uint32_t epoch = g_card_epoch.fetch_add(1) + 1;
    auto* args = new CardFetchArgs{card_url, epoch, auto_clear_sec};
    if (xTaskCreate(CardFetchTaskEntry, "stock_card", 6144, args, 3, nullptr) != pdPASS) {
        delete args;
        ESP_LOGW(TAG, "Failed to create stock_card task");
    }
}

void StockAssistant::ClearCard() {
    CancelClearTimer();
    uint32_t epoch = g_card_epoch.fetch_add(1) + 1;
    bool clear_banner = g_card_has_banner.load();
    g_card_active.store(false);
    g_card_has_banner.store(false);

    Application::GetInstance().Schedule([epoch, clear_banner]() {
        if (g_card_epoch.load() != epoch) return;
        auto display = Board::GetInstance().GetDisplay();
        if (display) {
#ifdef HAVE_LVGL
            display->SetPreviewImage(nullptr);
#endif
            if (clear_banner && Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                display->SetChatMessage("assistant", "");
                display->SetEmotion("neutral");
            }
        }
    });
}

void StockAssistant::RecordLastAlert(const std::string& summary) {
    std::lock_guard<std::mutex> lock(state_mtx_);
    last_alert_summary_ = summary;
    last_alert_time_ms_ = esp_timer_get_time() / 1000;
}

std::string StockAssistant::ProcessQueryResponse(const std::string& base_url, const std::string& json_body) {
    cJSON* root = cJSON_Parse(json_body.c_str());
    if (!root) {
        std::string trimmed = Trim(json_body);
        return trimmed.empty() ? "电脑股票服务返回了空数据。" : trimmed;
    }

    std::string card_url = ExtractStr(root, "card_url");
    if (card_url.empty()) {
        cJSON* data = cJSON_GetObjectItem(root, "data");
        if (cJSON_IsObject(data)) {
            card_url = ExtractStr(data, "card_url");
        }
    }
    if (!card_url.empty()) {
        ScheduleCardFetch(ResolveMediaUrl(base_url, card_url), DEFAULT_CARD_CLEAR_SEC);
    }

    std::string tts_text = ExtractStr(root, "tts_text");
    if (tts_text.empty()) tts_text = ExtractStr(root, "summary");
    if (tts_text.empty()) tts_text = ExtractStr(root, "message");
    if (tts_text.empty()) tts_text = ExtractStr(root, "text");
    if (tts_text.empty()) {
        std::string err = ExtractStr(root, "error");
        if (!err.empty()) {
            tts_text = "行情查询失败：" + err;
        }
    }
    cJSON_Delete(root);
    return tts_text.empty() ? "已向电脑行情端发起查询，但未收到摘要文本。" : tts_text;
}

std::string StockAssistant::QueryOverview(const std::string& view, int page) {
    std::string base_url = GetServerUrl();
    if (!CheckServerOnline(base_url)) {
        return "电脑股票服务当前未开启或局域网连不上（地址：" + base_url +
               "）。请先在电脑运行 finance_server1.py，或在管理页修改地址。";
    }

    std::string v = ToLowerAscii(Trim(view));
    if (v != "market" && v != "picks" && v != "pool" && v != "account" && v != "alerts") {
        v = "market";
    }
    if (page < 1) page = 1;

    std::string req_url = base_url + "/api/assistant/query?type=overview&view=" +
                          UrlEncode(v) + "&page=" + std::to_string(page);

    auto network = Board::GetInstance().GetNetwork();
    if (!network) return "当前网络不可用。";
    auto http = network->CreateHttp(4);
    if (!http) return "创建 HTTP 请求失败。";
    http->SetTimeout(4500);
    http->SetHeader("User-Agent", "XiaozhiStock/1.0");
    if (auto opened = http->Open("GET", req_url); !opened) {
        http->Close();
        return "连接电脑股票服务失败，请确认接口 /api/assistant/query 已开启。";
    }
    auto st = http->GetStatusCode();
    if (!st || *st != 200) {
        int code = st ? *st : -1;
        http->Close();
        return "电脑股票服务返回异常状态（HTTP " + std::to_string(code) + "）。";
    }
    std::string body = http->ReadAll();
    http->Close();
    return ProcessQueryResponse(base_url, body);
}

std::string StockAssistant::InspectStock(const std::string& stock,
                                         const std::string& detail,
                                         const std::string& strategy) {
    std::string s = Trim(stock);
    if (s.empty()) {
        return "请告诉我要查哪只股票的名称或代码。";
    }
    std::string base_url = GetServerUrl();
    if (!CheckServerOnline(base_url)) {
        return "电脑股票服务当前未开启或局域网连不上（地址：" + base_url + "）。";
    }

    std::string d = ToLowerAscii(Trim(detail));
    if (d != "strategy") d = "quick";
    std::string strat = Trim(strategy);

    std::string req_url = base_url + "/api/assistant/query?type=inspect&stock=" +
                          UrlEncode(s) + "&detail=" + UrlEncode(d);
    if (!strat.empty()) {
        req_url += "&strategy=" + UrlEncode(strat);
    }

    auto network = Board::GetInstance().GetNetwork();
    if (!network) return "当前网络不可用。";
    auto http = network->CreateHttp(4);
    if (!http) return "创建 HTTP 请求失败。";
    // 池外显式算单策略可能需要 2~4 秒，超时给 6 秒
    http->SetTimeout(d == "strategy" ? 6000 : 4000);
    http->SetHeader("User-Agent", "XiaozhiStock/1.0");
    if (auto opened = http->Open("GET", req_url); !opened) {
        http->Close();
        return "查询《" + s + "》失败，请检查电脑端行情服务。";
    }
    auto st = http->GetStatusCode();
    if (!st || *st != 200) {
        int code = st ? *st : -1;
        http->Close();
        return "查询《" + s + "》时电脑端返回异常（HTTP " + std::to_string(code) + "）。";
    }
    std::string body = http->ReadAll();
    http->Close();
    return ProcessQueryResponse(base_url, body);
}

std::string StockAssistant::DoAction(const std::string& action,
                                     const std::string& stock,
                                     const std::string& param) {
    std::string act = ToLowerAscii(Trim(action));
    std::string s = Trim(stock);
    std::string p = Trim(param);

    if (act == "clear_card" || act == "hide_card" || act == "close_card") {
        ClearCard();
        return "已收起股票卡片。";
    }

    // 测试预警静音优先本地即时生效，即使电脑离线也能操作
    bool local_mute_changed = false;
    bool new_mute_state = IsTestMuted();
    if (act == "ack_alert") {
        std::string low_p = ToLowerAscii(p);
        if (low_p.find("unmute") != std::string::npos || p.find("取消静音") != std::string::npos ||
            p.find("恢复") != std::string::npos || p.find("开启") != std::string::npos) {
            SetTestMuted(false);
            new_mute_state = false;
            local_mute_changed = true;
        } else if (low_p.find("mute") != std::string::npos || p.find("静音") != std::string::npos) {
            SetTestMuted(true);
            new_mute_state = true;
            local_mute_changed = true;
        }
        ClearCard();
    }

    std::string base_url = GetServerUrl();
    if (!CheckServerOnline(base_url)) {
        if (local_mute_changed) {
            return new_mute_state ? "已在本机将测试预警设为静音（电脑端当前离线，联网后建议再同步一次）。"
                                  : "已在本机恢复测试预警播报。";
        }
        if (act == "ack_alert") {
            return "已确认并收起当前预警卡片（电脑端当前离线，未同步已读状态）。";
        }
        return "电脑股票服务当前未开启（地址：" + base_url + "），暂时无法保存该操作。";
    }

    std::string req_url = base_url + "/api/assistant/action?action=" + UrlEncode(act) +
                          "&stock=" + UrlEncode(s) + "&param=" + UrlEncode(p);
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return "当前网络不可用。";
    auto http = network->CreateHttp(4);
    if (!http) return "创建 HTTP 请求失败。";
    http->SetTimeout(4000);
    http->SetHeader("User-Agent", "XiaozhiStock/1.0");
    if (auto opened = http->Open("GET", req_url); !opened) {
        http->Close();
        return local_mute_changed ? (new_mute_state ? "已在本机静音测试预警。" : "已在本机恢复测试预警。")
                                  : "向电脑行情端发送操作指令失败。";
    }
    auto st = http->GetStatusCode();
    if (!st || *st != 200) {
        int code = st ? *st : -1;
        http->Close();
        return local_mute_changed ? (new_mute_state ? "已在本机静音测试预警。" : "已在本机恢复测试预警。")
                                  : ("电脑端执行操作失败（HTTP " + std::to_string(code) + "）。");
    }
    std::string body = http->ReadAll();
    http->Close();
    return ProcessQueryResponse(base_url, body);
}

bool StockAssistant::HandlePushAlertJson(const std::string& json_body, std::string& out_reply) {
    cJSON* root = cJSON_Parse(json_body.c_str());
    if (!root) {
        out_reply = "{\"ok\":false,\"error\":\"invalid_json\"}";
        return false;
    }

    std::string title = Trim(ExtractStr(root, "title"));
    std::string tts_text = Trim(ExtractStr(root, "tts_text"));
    std::string level = Trim(ExtractStr(root, "level"));
    std::string card_url = Trim(ExtractStr(root, "card_url"));
    std::string audio_url = Trim(ExtractStr(root, "audio_url"));
    bool is_test = ExtractBool(root, "is_test") || ToLowerAscii(level) == "test";
    cJSON_Delete(root);

    if (is_test && IsTestMuted()) {
        ESP_LOGI(TAG, "Muted TEST stock alert skipped: %s", title.c_str());
        out_reply = "{\"ok\":true,\"skipped\":\"test_muted\"}";
        return true;
    }

    if (title.empty() && tts_text.empty() && card_url.empty() && audio_url.empty()) {
        out_reply = "{\"ok\":false,\"error\":\"empty_alert\"}";
        return false;
    }

    if (alert_busy_.exchange(true)) {
        out_reply = "{\"ok\":false,\"error\":\"alert_busy\"}";
        return false;
    }

    std::string base_url = GetServerUrl();
    card_url = ResolveMediaUrl(base_url, card_url);
    audio_url = ResolveMediaUrl(base_url, audio_url);
    RecordLastAlert(title.empty() ? tts_text : title);

    auto* args = new PushAlertArgs{title, tts_text, level, card_url, audio_url, &alert_busy_};
    if (xTaskCreate(PushAlertTaskEntry, "stock_alert", 10240, args, 4, nullptr) != pdPASS) {
        alert_busy_.store(false);
        delete args;
        out_reply = "{\"ok\":false,\"error\":\"oom\"}";
        return false;
    }

    out_reply = "{\"ok\":true}";
    return true;
}

std::string StockAssistant::GetStatusJson() {
    std::string base_url = GetServerUrl();
    bool online = CheckServerOnline(base_url);
    bool muted = IsTestMuted();
    std::string last_summary;
    int64_t last_ms = 0;
    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        last_summary = last_alert_summary_;
        last_ms = last_alert_time_ms_;
    }

    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "server_url", base_url.c_str());
    cJSON_AddBoolToObject(obj, "online", online);
    cJSON_AddBoolToObject(obj, "mute_test", muted);
    cJSON_AddBoolToObject(obj, "card_active", g_card_active.load());
    cJSON_AddStringToObject(obj, "last_alert", last_summary.c_str());
    cJSON_AddNumberToObject(obj, "last_alert_uptime_ms", static_cast<double>(last_ms));
    char* str = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    std::string res = str ? str : "{}";
    if (str) free(str);
    return res;
}
