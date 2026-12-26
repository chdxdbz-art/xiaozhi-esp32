#include "alarm_manager.h"
#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "music_player.h"
#include "sd_novel_manager.h"
#include "settings.h"
#include "audio_codec.h"

#include <cJSON.h>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <dirent.h>


static const char* TAG = "AlarmManager";

void AlarmManager::Init() {
    if (initialized_) return;
    initialized_ = true;

    LoadFromNvs();
    ESP_LOGI(TAG, "Initialized with %u alarms, sleep_enabled=%d (%02d:%02d-%02d:%02d)",
             static_cast<unsigned>(alarms_.size()), sleep_enabled_,
             sleep_start_min_ / 60, sleep_start_min_ % 60,
             sleep_end_min_ / 60, sleep_end_min_ % 60);
}

void AlarmManager::LoadFromNvs() {
    Settings settings("alarm", false);
    sleep_enabled_ = settings.GetInt("sleep_en", 0) != 0;
    sleep_start_min_ = settings.GetInt("sleep_s", 60);
    sleep_end_min_ = settings.GetInt("sleep_e", 510);

    alarms_.clear();
    std::string json_str = settings.GetString("list");
    if (json_str.empty()) return;

    cJSON* arr = cJSON_Parse(json_str.c_str());
    if (!cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        return;
    }

    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        cJSON* id = cJSON_GetObjectItem(item, "id");
        cJSON* t = cJSON_GetObjectItem(item, "t");
        cJSON* l = cJSON_GetObjectItem(item, "l");
        if (cJSON_IsNumber(id) && cJSON_IsNumber(t) && cJSON_IsString(l)) {
            alarms_.push_back({id->valueint, static_cast<time_t>(t->valuedouble), l->valuestring});
        }
    }
    cJSON_Delete(arr);
}

void AlarmManager::SaveAlarmsToNvs() {
    cJSON* arr = cJSON_CreateArray();
    for (const auto& a : alarms_) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "id", a.id);
        cJSON_AddNumberToObject(obj, "t", static_cast<double>(a.trigger_time));
        cJSON_AddStringToObject(obj, "l", a.label.c_str());
        cJSON_AddItemToArray(arr, obj);
    }
    char* str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (str) {
        Settings settings("alarm", true);
        settings.SetString("list", str);
        free(str);
    }
}

std::string AlarmManager::SetCountdown(int minutes, const std::string& label) {
    if (minutes <= 0) return "倒计时分钟数必须大于 0。";
    time_t now = time(nullptr);
    if (now < 1700000000) return "系统时间尚未同步，请稍后再试。";

    int next_id = alarms_.empty() ? 1 : (alarms_.back().id + 1);
    std::string text = label.empty() ? "时间到了" : label;
    alarms_.push_back({next_id, now + minutes * 60, text});
    SaveAlarmsToNvs();
    return "好的，已设置 " + std::to_string(minutes) + " 分钟后的本地闹钟：" + text;
}

std::string AlarmManager::SetTimeAlarm(int hour, int minute, const std::string& label) {
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        return "时间格式不正确。";
    }
    time_t now = time(nullptr);
    if (now < 1700000000) return "系统时间尚未同步，请稍后再试。";

    struct tm tm_now = {};
    localtime_r(&now, &tm_now);
    char cur_buf[16];
    snprintf(cur_buf, sizeof(cur_buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);

    tm_now.tm_hour = hour;
    tm_now.tm_min = minute;
    tm_now.tm_sec = 0;
    time_t target = mktime(&tm_now);
    if (target <= now) {
        target += 24 * 3600; // 今天这个时间已过，自动定到明天
    }

    int next_id = alarms_.empty() ? 1 : (alarms_.back().id + 1);
    std::string text = label.empty() ? "闹钟时间到了" : label;
    alarms_.push_back({next_id, target, text});
    SaveAlarmsToNvs();

    char buf[32];
    snprintf(buf, sizeof(buf), "%02d:%02d", hour, minute);
    return "当前芯片时间 " + std::string(cur_buf) + "，已设置 " + std::string(buf) + " 的本地闹钟：" + text;
}

std::string AlarmManager::ListAlarms() {
    time_t now = time(nullptr);
    struct tm tm_cur = {};
    localtime_r(&now, &tm_cur);
    char cur_buf[16];
    snprintf(cur_buf, sizeof(cur_buf), "%02d:%02d", tm_cur.tm_hour, tm_cur.tm_min);

    if (alarms_.empty()) return "当前芯片时间 " + std::string(cur_buf) + "，没有设置任何本地闹钟。";
    std::string res = "当前芯片时间 " + std::string(cur_buf) + "，本地闹钟有：";
    for (const auto& a : alarms_) {
        struct tm t = {};
        localtime_r(&a.trigger_time, &t);
        char buf[32];
        snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
        res += std::string(buf) + "（" + a.label + "）；";
    }
    return res;
}

std::string AlarmManager::ClearAlarms() {
    alarms_.clear();
    SaveAlarmsToNvs();
    StopRinging();
    return "已清空所有本地闹钟。";
}

std::string AlarmManager::SetSleepSchedule(bool enable, int start_hour, int start_min,
                                           int end_hour, int end_min) {
    sleep_enabled_ = enable;
    if (enable) {
        sleep_start_min_ = std::clamp(start_hour, 0, 23) * 60 + std::clamp(start_min, 0, 59);
        sleep_end_min_ = std::clamp(end_hour, 0, 23) * 60 + std::clamp(end_min, 0, 59);
    }
    Settings settings("alarm", true);
    settings.SetInt("sleep_en", sleep_enabled_ ? 1 : 0);
    settings.SetInt("sleep_s", sleep_start_min_);
    settings.SetInt("sleep_e", sleep_end_min_);

    if (!enable) return "已关闭定时深度睡眠。";
    char buf[160];
    snprintf(buf, sizeof(buf), "已开启定时深度睡眠：每天 %02d:%02d 到 %02d:%02d 休眠，其余时间保持待机。",
             sleep_start_min_ / 60, sleep_start_min_ % 60,
             sleep_end_min_ / 60, sleep_end_min_ % 60);
    return std::string(buf);
}

void AlarmManager::StopRinging() {
    if (!ringing_) return;
    ringing_ = false;
    ring_seconds_ = 0;
    sd_gap_seconds_ = 0;
    sleep_grace_until_ = time(nullptr) + 180; // 关闹钟后 3 分钟内不进入深度睡眠

    if (using_sd_ringtone_) {
        using_sd_ringtone_ = false;
        MusicPlayer::GetInstance().Stop();
    }

    if (saved_volume_ >= 0) {
        auto codec = Board::GetInstance().GetAudioCodec();
        if (codec) codec->SetOutputVolume(saved_volume_);
        saved_volume_ = -1;
    }

    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    auto display = Board::GetInstance().GetDisplay();
    if (display) display->SetChatMessage("system", "");
}

void AlarmManager::OnClockTick() {
    if (!initialized_) return;
    time_t now = time(nullptr);
    if (now < 1700000000) return;

    // 1. 正在响铃：最长响 180 秒（3 分钟）自动停
    if (ringing_) {
        ring_seconds_++;
        if (ring_seconds_ >= 180) {
            StopRinging();
            return;
        }

        if (using_sd_ringtone_) {
            // SD 卡铃声播完一遍后留 3 秒安静空隙（方便喊“小柚子”），再循环播下一遍
            if (MusicPlayer::GetInstance().IsPlaying()) {
                sd_gap_seconds_ = 0;
            } else {
                sd_gap_seconds_++;
                if (sd_gap_seconds_ >= 3) {
                    sd_gap_seconds_ = 0;
                    MusicPlayer::GetInstance().PlayLocal("alarm.mp3");
                }
            }
        } else {
            // 默认清脆提示音：每 4 秒响一声，中间留足空隙方便语音叫停
            if (ring_seconds_ % 4 == 0) {
                auto codec = Board::GetInstance().GetAudioCodec();
                if (codec && !codec->output_enabled()) {
                    codec->EnableOutput(true);
                }
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
        }
        return;
    }

    // 2. 检查是否有到点的本地闹钟
    bool changed = false;
    for (auto it = alarms_.begin(); it != alarms_.end();) {
        if (now >= it->trigger_time) {
            ringing_ = true;
            ring_seconds_ = 0;
            sd_gap_seconds_ = 0;
            using_sd_ringtone_ = false;
            ringing_label_ = it->label;
            it = alarms_.erase(it);
            changed = true;

            MusicPlayer::GetInstance().Stop();
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            auto codec = Board::GetInstance().GetAudioCodec();
            if (codec) {
                codec->EnableOutput(true);
                saved_volume_ = codec->output_volume();
                codec->SetOutputVolume(70); // 70% 清晰响亮，且不容易盖住唤醒词
            }

            auto display = Board::GetInstance().GetDisplay();
            if (display) {
                std::string msg = "⏰ 闹钟：" + ringing_label_;
                display->SetChatMessage("system", msg.c_str());
            }

            // 优先检测 SD 卡里的 alarm.mp3，没有则用默认清脆提示音
            bool has_sd_alarm = false;
            if (SdNovelManager::GetInstance().InitSdCard()) {
                FILE* fp = fopen("/sdcard/alarm.mp3", "rb");
                if (fp) {
                    fclose(fp);
                    has_sd_alarm = true;
                }
            }

            if (has_sd_alarm) {
                using_sd_ringtone_ = true;
                MusicPlayer::GetInstance().PlayLocal("alarm.mp3");
                ESP_LOGI(TAG, "Local alarm triggered (SD alarm.mp3): %s", ringing_label_.c_str());
            } else {
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
                ESP_LOGI(TAG, "Local alarm triggered (default chime): %s", ringing_label_.c_str());
            }
            break;
        } else {
            ++it;
        }
    }
    if (changed) {
        SaveAlarmsToNvs();
        return;
    }

    // 3. 检查是否处于定时深度睡眠时段
    CheckDeepSleep(now);
}

void AlarmManager::CheckDeepSleep(time_t now) {
    if (!sleep_enabled_) return;
    if (now < sleep_grace_until_) return; // 刚关闹钟 3 分钟内不睡
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) return;
    if (MusicPlayer::GetInstance().IsPlaying()) return;

    struct tm tm_now = {};
    localtime_r(&now, &tm_now);
    int cur_min = tm_now.tm_hour * 60 + tm_now.tm_min;

    bool in_window = false;
    int mins_until_end = 0;
    if (sleep_start_min_ < sleep_end_min_) {
        // 同日时段，如 01:00 - 08:30
        if (cur_min >= sleep_start_min_ && cur_min < sleep_end_min_) {
            in_window = true;
            mins_until_end = sleep_end_min_ - cur_min;
        }
    } else if (sleep_start_min_ > sleep_end_min_) {
        // 跨夜时段，如 23:00 - 07:30
        if (cur_min >= sleep_start_min_ || cur_min < sleep_end_min_) {
            in_window = true;
            mins_until_end = (cur_min >= sleep_start_min_)
                                 ? (24 * 60 - cur_min + sleep_end_min_)
                                 : (sleep_end_min_ - cur_min);
        }
    }
    if (!in_window) return;

    int64_t sleep_sec = static_cast<int64_t>(mins_until_end) * 60 - tm_now.tm_sec;

    // 关键保护：如果休眠期间有更早的本地闹钟，提前 20 秒唤醒，绝不漏响
    for (const auto& a : alarms_) {
        int64_t diff = static_cast<int64_t>(a.trigger_time - now) - 20;
        if (diff < sleep_sec) {
            sleep_sec = diff;
        }
    }
    if (sleep_sec < 30) return; // 离闹钟或醒来不到 30 秒就不睡了

    ESP_LOGI(TAG, "Entering deep sleep for %lld seconds (press BOOT to wake early)", sleep_sec);
    auto backlight = Board::GetInstance().GetBacklight();
    if (backlight) backlight->SetBrightness(0, false);

    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(sleep_sec) * 1000000ULL);
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0); // 支持按 BOOT 键提前唤醒
    esp_deep_sleep_start();
}

std::string AlarmManager::SetRingtone(const std::string& filename) {
    if (filename.empty() || filename == "default" || filename == "默认" || filename == "清脆提示音") {
        ringtone_file_.clear();
        Settings s("alarm_cfg", true);
        s.SetString("ringtone", "");
        return "已将闹钟铃声恢复为默认清脆提示音。";
    }

    if (!SdNovelManager::GetInstance().InitSdCard()) {
        return "未检测到 SD 卡，请先插好 SD 卡后再设置歌曲铃声。";
    }

    std::string matched;
    std::string exact_path = "/sdcard/" + filename;
    if (FILE* fp = fopen(exact_path.c_str(), "rb")) {
        fclose(fp);
        matched = filename;
    } else {
        DIR* dir = opendir("/sdcard");
        if (dir) {
            struct dirent* entry;
            while ((entry = readdir(dir)) != nullptr) {
                std::string name = entry->d_name;
                if (name.size() > 4) {
                    std::string ext = name.substr(name.size() - 4);
                    std::transform(ext.begin(), ext.end(), ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (ext == ".mp3" && name.find(filename) != std::string::npos) {
                        matched = name;
                        break;
                    }
                }
            }
            closedir(dir);
        }
    }

    if (matched.empty()) {
        return "在 SD 卡里没有找到包含《" + filename + "》的 MP3 歌曲。";
    }

    ringtone_file_ = matched;
    Settings s("alarm_cfg", true);
    s.SetString("ringtone", ringtone_file_);
    return "已将闹钟铃声设置为：" + ringtone_file_ + "。";
}
