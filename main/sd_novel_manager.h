// Final release: novel 3-screen auto-flip + resume auto-read + SD CRC32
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

    // 读取指定小说的下一页（模式一单次连读最多 3 屏减少云端翻页卡顿，模式二单次读 1 屏）
    std::string ReadNextPage(const std::string& filename, bool update_display = true);

    // 云端每播报一句时回调：在 3 屏连播批次内自动本地无缝翻屏，不中断语音
    void OnSpokenSentence(const std::string& sentence);

    // 本批次朗读自然结束时提交整批书签（确保不漏存最后一屏进度）
    void CommitBatchBookmark();

    // 自动连播与阅读会话状态控制
    void SetAutoRead(bool enable, const std::string& filename = "", bool update_preference = true);
    void ResumeAutoReadIfPreferred();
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

    struct ScreenPage {
        std::string body;
        std::string compact_body;  // 去除空白与标点，用于模糊匹配当前朗读句子
        std::string footer;
        std::string chapter;
        long end_offset = 0;
        size_t cumulative_compact_bytes = 0;
    };

    bool sd_mounted_ = false;
    std::atomic<bool> auto_reading_{false};
    std::atomic<bool> preferred_auto_mode_{true};
    std::atomic<bool> reading_session_{false};
    std::atomic<bool> pending_next_page_{false};
    mutable std::mutex state_mtx_;
    std::string current_book_;
    std::string current_chapter_;
    std::vector<ScreenPage> batch_pages_;
    size_t batch_page_idx_ = 0;
    size_t batch_spoken_compact_bytes_ = 0;
    httpd_handle_t server_ = nullptr;

    long LoadBookmark(const std::string& filename);
    void SaveBookmark(const std::string& filename, long offset);
    std::string LoadChapterName(const std::string& filename);
    void SaveChapterName(const std::string& filename, const std::string& chapter);
};

#endif // SD_NOVEL_MANAGER_H
