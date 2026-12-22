#ifndef SD_NOVEL_MANAGER_H
#define SD_NOVEL_MANAGER_H

#include <string>
#include <vector>
#include <esp_http_server.h>

class SdNovelManager {
public:
    static SdNovelManager& GetInstance() {
        static SdNovelManager instance;
        return instance;
    }

    // 初始化并挂载 SPI SD 卡 (CS=10, MOSI=11, SCK=12, MISO=13)
    bool InitSdCard();

    // 启动局域网 Wi-Fi 传文件网页 (端口 80)
    bool StartWebServer();

    // 获取 SD 卡里所有 .txt 小说列表
    std::string ListNovels();

    // 读取指定小说的下一页（自动防中文乱码并保存进度）
    std::string ReadNextPage(const std::string& filename);

    // 自动连播状态控制
    void SetAutoRead(bool enable, const std::string& filename = "");
    bool IsAutoReading() const { return auto_reading_; }
    std::string GetCurrentBook() const { return current_book_; }

    // 播放完毕后触发下一页的标志位
    void SetPendingNextPage(bool pending) { pending_next_page_ = pending; }
    bool ConsumePendingNextPage() {
        bool v = pending_next_page_;
        pending_next_page_ = false;
        return v;
    }

private:
    SdNovelManager() = default;
    ~SdNovelManager() = default;

    bool sd_mounted_ = false;
    bool auto_reading_ = false;
    bool pending_next_page_ = false;
    std::string current_book_;
    httpd_handle_t server_ = nullptr;

    long LoadBookmark(const std::string& filename);
    void SaveBookmark(const std::string& filename, long offset);
};

#endif // SD_NOVEL_MANAGER_H
