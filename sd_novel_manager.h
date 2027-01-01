#ifndef SD_NOVEL_MANAGER_H
#define SD_NOVEL_MANAGER_H

#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <esp_http_server.h>

class SdNovelManager {
public:
    static SdNovelManager& GetInstance() {
        static SdNovelManager instance;
        return instance;
    }

    // 初始化并挂载 SPI2 SD 卡 (CS=11, MOSI=12, SCK=13, MISO=14)
    bool InitSdCard();

    // 启动局域网 Wi-Fi 传文件及配置网页 (端口 80)
    bool StartWebServer();

    // 获取 SD 卡里所有 .txt 小说列表
    std::string ListNovels();

    // 模糊/精确解析 SD 卡中的小说文件名
    std::string ResolveFilename(const std::string& raw_name);

    // 跳转到指定章节（支持“第25章”“第二十五回”“25”“序章”或章节标题关键词）
    bool JumpToChapter(const std::string& filename, const std::string& chapter_query,
                       std::string& out_matched_heading, std::string& out_error);

    // 读取指定小说的下一页（按 240x320 彩屏整页行数与自然句号动态分页，并自动同步彩屏与书签）
    std::string ReadNextPage(const std::string& filename, bool update_display = true);

    // 自动连播与阅读会话状态控制
    void SetAutoRead(bool enable, const std::string& filename = "");
    void StopReading(bool hide_ui = true);

    bool IsAutoReading() const { return auto_reading_.load(); }
    bool IsReadingSession() const { return reading_session_.load(); }
    std::string GetCurrentBook() const;
    std::string GetCurrentChapter() const;

    // 播放完毕后触发下一页的标志位
    void SetPendingNextPage(bool pending) { pending_next_page_.store(pending); }
    bool IsPendingNextPage() const { return pending_next_page_.load(); }
    bool ConsumePendingNextPage() { return pending_next_page_.exchange(false); }

private:
    SdNovelManager() = default;
    ~SdNovelManager() = default;

    bool sd_mounted_ = false;
    std::atomic<bool> auto_reading_{false};
    std::atomic<bool> reading_session_{false};
    std::atomic<bool> pending_next_page_{false};
    mutable std::mutex state_mtx_;
    std::string current_book_;
    std::string current_chapter_;
    httpd_handle_t server_ = nullptr;

    long LoadBookmark(const std::string& filename);
    void SaveBookmark(const std::string& filename, long offset);
    std::string LoadChapterName(const std::string& filename);
    void SaveChapterName(const std::string& filename, const std::string& chapter);
};

#endif // SD_NOVEL_MANAGER_H
