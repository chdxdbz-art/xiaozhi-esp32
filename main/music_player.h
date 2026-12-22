#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <atomic>
#include <string>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class MusicPlayer {
public:
    static MusicPlayer& GetInstance() {
        static MusicPlayer instance;
        return instance;
    }

    // 在线免会员搜歌并流式播放
    std::string PlayOnline(const std::string& song_name, const std::string& artist = "");

    // 播放 SD 卡里的本地 MP3 文件
    std::string PlayLocal(const std::string& filename);

    // 列出 SD 卡里所有 .mp3 歌曲
    std::string ListLocalSongs();

    // 停止当前播放（语音打断或喊暂停时调用）
    void Stop();

    bool IsPlaying() const { return playing_.load(); }

    // 获取/保存自定义音乐接口地址（存 NVS，网页可随时修改）
    std::string GetApiUrl();
    void SetApiUrl(const std::string& url);

private:
    MusicPlayer() = default;
    ~MusicPlayer() { Stop(); }

    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
    TaskHandle_t task_handle_ = nullptr;

    struct PlayTaskParams {
        bool is_local = false;
        std::string target; // 本地文件路径 或 在线 MP3 URL
        std::string title;  // 屏幕显示的歌名
    };

    static void PlayTaskEntry(void* arg);
    void RunPlayback(const PlayTaskParams& params);
    void StreamAndDecode(bool is_local, const std::string& target, const std::string& title);
};

#endif // MUSIC_PLAYER_H
