#ifndef MUSIC_PLAYER_H
#define MUSIC_PLAYER_H

#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdint>

struct FavoriteSong {
    std::string song;
    std::string artist;
    int index = 1;
};

class MusicPlayer {
public:
    static MusicPlayer& GetInstance() {
        static MusicPlayer instance;
        return instance;
    }

    std::string PlayOnline(const std::string& song_name, const std::string& artist = "",
                           int index = 1, bool loop = false);
    std::string ManageFavorites(const std::string& action, const std::string& song_name = "");
    std::string PlayLocal(const std::string& filename, bool loop = false);
    std::string ListLocalSongs();
    void Stop();
    void PauseForVoice();
    bool HasLyrics() const { return has_lyrics_.load(); }

    bool IsPlaying() const { return playing_.load(); }
    std::string GetApiUrl();
    void SetApiUrl(const std::string& url);

private:
    MusicPlayer() = default;
    ~MusicPlayer() { Stop(); }

    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> paused_for_voice_{false};
    std::atomic<int64_t> pause_start_us_{0};
    std::atomic<bool> has_lyrics_{false};
    TaskHandle_t task_handle_ = nullptr;

    std::mutex meta_mtx_;
    FavoriteSong current_song_;

    struct PlayTaskParams {
        bool is_local = false;
        bool is_fav_loop = false;
        bool is_single_loop = false;
        std::string target;
        std::string title;
    };

    static void PlayTaskEntry(void* arg);
    void RunPlayback(const PlayTaskParams& params);
    bool StreamAndDecode(bool is_local, const std::string& target, const std::string& title,
                         bool is_single_loop = false);

    bool ResolveOnlineUrl(const std::string& song_name, const std::string& artist, int index,
                          std::string& out_url, std::string& out_title);
    std::vector<FavoriteSong> LoadFavorites();
    void SaveFavorites(const std::vector<FavoriteSong>& favs);
};

#endif // MUSIC_PLAYER_H
