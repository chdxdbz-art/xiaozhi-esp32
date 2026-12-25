#ifndef ALARM_MANAGER_H
#define ALARM_MANAGER_H

#include <ctime>
#include <string>
#include <vector>

struct LocalAlarm {
    int id = 0;
    time_t trigger_time = 0;
    std::string label;
};

class AlarmManager {
public:
    static AlarmManager& GetInstance() {
        static AlarmManager instance;
        return instance;
    }

    // 初始化（加载 NVS 里的闹钟和休眠时段）
    void Init();

    // 每秒由 Application::Run() 的 CLOCK_TICK 调用一次
    void OnClockTick();

    // 语音工具接口
    std::string SetCountdown(int minutes, const std::string& label);
    std::string SetTimeAlarm(int hour, int minute, const std::string& label);
    std::string ListAlarms();
    std::string ClearAlarms();

    // 定时深度睡眠设置（例如 1:00 到 8:30）
    std::string SetSleepSchedule(bool enable, int start_hour, int start_min, int end_hour, int end_min);

    std::string SetRingtone(const std::string& filename);
    std::string GetRingtone() const { return ringtone_file_; }

    // 响铃控制
    bool IsRinging() const { return ringing_; }
    void StopRinging();

private:
    AlarmManager() = default;
    ~AlarmManager() = default;

    bool initialized_ = false;
    bool ringing_ = false;
    int ring_seconds_ = 0;
    int saved_volume_ = -1;
    time_t sleep_grace_until_ = 0;
    bool using_sd_ringtone_ = false;
    int sd_gap_seconds_ = 0;
    std::string ringing_label_;
    std::string ringtone_file_;
    std::vector<LocalAlarm> alarms_;

    // 深度睡眠时段（单位：从 00:00 起的分钟数）
    bool sleep_enabled_ = false;
    int sleep_start_min_ = 60;   // 默认 01:00
    int sleep_end_min_ = 510;    // 默认 08:30

    void LoadFromNvs();
    void SaveAlarmsToNvs();
    void CheckDeepSleep(time_t now);
};

#endif // ALARM_MANAGER_H
