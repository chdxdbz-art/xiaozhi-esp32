#ifndef _STOCK_ASSISTANT_H_
#define _STOCK_ASSISTANT_H_

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

class StockAssistant {
public:
    static StockAssistant& GetInstance() {
        static StockAssistant instance;
        return instance;
    }

    // 电脑端行情服务地址（默认 http://192.168.1.3:8080，可通过管理页实时修改，免重刷）
    std::string GetServerUrl();
    void SetServerUrl(const std::string& url);

    // 测试预警静音开关（持久化在 NVS）
    bool IsTestMuted();
    void SetTestMuted(bool muted);

    // 0.35s 快速探活电脑端（关机或服务未开时秒返回 false）
    bool CheckServerOnline(const std::string& base_url = "");

    // ---- 3 个高聚合 MCP 工具对应的业务逻辑 ----
    // 1. 全景看板：view = market | picks | pool | account | alerts
    std::string QueryOverview(const std::string& view, int page = 1);

    // 2. 单股查询：detail = quick | strategy，支持可选单策略名（如 "布林带" / "MACD"）
    std::string InspectStock(const std::string& stock,
                             const std::string& detail = "quick",
                             const std::string& strategy = "");

    // 3. 预警与自选管理：action = set_profit_alert | add_test_watch | add_pool | ack_alert | clear_card
    std::string DoAction(const std::string& action,
                         const std::string& stock = "",
                         const std::string& param = "");

    // ---- 主动推送通道（供 sd_novel_manager.cc 的 POST /api/stock_alert 调用）----
    // 返回 true 表示已接收（含静音跳过），false 表示 JSON 无效或系统繁忙
    bool HandlePushAlertJson(const std::string& json_body, std::string& out_reply);

    // 状态查询（供管理页 GET /api/stock_status 调用）
    std::string GetStatusJson();

    // 立即收起彩屏股票卡片
    void ClearCard();

private:
    StockAssistant() = default;
    ~StockAssistant() = default;
    StockAssistant(const StockAssistant&) = delete;
    StockAssistant& operator=(const StockAssistant&) = delete;

    std::string NormalizeUrl(const std::string& raw);
    std::string ResolveMediaUrl(const std::string& base_url, const std::string& raw_url);
    std::string ProcessQueryResponse(const std::string& base_url, const std::string& json_body);
    void ScheduleCardFetch(const std::string& card_url, int auto_clear_sec);
    void CancelClearTimer();
    void StartClearTimer(uint32_t epoch, int delay_sec);
    void RecordLastAlert(const std::string& summary);

    std::mutex state_mtx_;
    std::string last_alert_summary_;
    int64_t last_alert_time_ms_ = 0;
    std::atomic<bool> alert_busy_{false};
};

#endif  // _STOCK_ASSISTANT_H_
