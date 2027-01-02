// Final release: music single-loop + novel resume auto-read
#include "mcp_tools.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <nvs.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "application.h"
#include "board.h"
#include "display.h"
#include "lvgl_image.h"
#include "lvgl_theme.h"
#include "mcp_server.h"
#include "settings.h"
#include "sd_novel_manager.h"
#include "music_player.h"
#include "stock_assistant.h"
#include "alarm_manager.h"
#include "astro_ephemeris.h"
#include "web_search_format.h"

#define TAG "MCP"

namespace {

constexpr char kTavilyToolName[] = "self.tavily.web_search";
constexpr char kTavilyApiKeyNvsKey[] = "tavily_api_key";
constexpr char kFirecrawlToolName[] = "self.firecrawl.web_search";
constexpr char kFirecrawlApiKeyNvsKey[] = "firecrawl_key";

bool IsValidApiKey(std::string_view key, std::size_t max_length) {
    return key.size() <= max_length &&
           std::all_of(key.begin(), key.end(), [](unsigned char c) { return c > ' ' && c < 0x7f; });
}

std::string LoadApiKey(const char* nvs_key, std::size_t max_length) {
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return {};
    }
    std::string key(max_length + 1, '\0');
    std::size_t size = key.size();
    auto error = nvs_get_str(nvs, nvs_key, key.data(), &size);
    nvs_close(nvs);
    key.resize(error == ESP_OK ? std::strlen(key.c_str()) : 0);
    return IsValidApiKey(key, max_length) ? key : "";
}

esp_err_t StoreApiKey(const char* nvs_key, const std::string& key) {
    nvs_handle_t nvs;
    auto result = nvs_open("wifi", NVS_READWRITE, &nvs);
    if (result != ESP_OK) {
        return result;
    }
    if (!key.empty()) {
        result = nvs_set_str(nvs, nvs_key, key.c_str());
    } else {
        result = nvs_erase_key(nvs, nvs_key);
        if (result == ESP_ERR_NVS_NOT_FOUND) {
            result = ESP_OK;
        }
    }
    if (result == ESP_OK) {
        result = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return result;
}

std::expected<std::string, std::string> PostSearch(const std::string& provider, const char* url,
                                                   const std::string& key, cJSON* request,
                                                   bool clip_strings) {
    CJsonStringUniquePtr body(cJSON_PrintUnformatted(request));
    if (!body) {
        return std::unexpected("Could not encode " + provider + " request");
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(4) : nullptr;
    if (!http) {
        return std::unexpected("Network unavailable");
    }
    http->SetTimeout(8000);
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("Authorization", "Bearer " + key);
    http->SetContent(std::string(body.get()));
    if (auto opened = http->Open("POST", url); !opened) {
        return std::unexpected("Could not connect to " + provider + ": " +
                               opened.error().ToString());
    }

    auto status = http->GetStatusCode();
    if (!status) {
        return std::unexpected("Could not read " + provider +
                               " status: " + status.error().ToString());
    }
    if (*status != 200) {
        return std::unexpected(provider + " returned HTTP " + std::to_string(*status));
    }
    auto response =
        clip_strings ? ReadJsonClipped(*http, kMaxWebSearchResponseBytes, kMaxWebSearchStringBytes)
                     : ReadBounded(*http, kMaxWebSearchResponseBytes);
    http->Close();
    return response;
}

bool HasSearchQuery(const std::string& query) {
    return query.find_first_not_of(" \t\r\n") != std::string::npos;
}

ToolResult SearchTavily(const PropertyList& properties) {
    auto key = LoadApiKey(kTavilyApiKeyNvsKey, McpTools::kTavilyApiKeyMaxLength);
    if (key.empty()) {
        return std::unexpected("Tavily API key has been cleared");
    }
    auto query = properties["query"].value<std::string>();
    if (!HasSearchQuery(query)) {
        return std::unexpected("Enter a search query");
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "max_results", 3) ||
        !cJSON_AddBoolToObject(request.get(), "include_answer", true)) {
        return std::unexpected("Could not create Tavily request");
    }
    auto response =
        PostSearch("Tavily", "https://api.tavily.com/search", key, request.get(), false);
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatWebSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
}

ToolResult SearchFirecrawl(const PropertyList& properties) {
    auto key = LoadApiKey(kFirecrawlApiKeyNvsKey, McpTools::kFirecrawlApiKeyMaxLength);
    if (key.empty()) {
        return std::unexpected("Firecrawl API key has been cleared");
    }
    auto query = properties["query"].value<std::string>();
    if (!HasSearchQuery(query)) {
        return std::unexpected("Enter a search query");
    }

    CJsonUniquePtr request(cJSON_CreateObject());
    if (!request || !cJSON_AddStringToObject(request.get(), "query", query.c_str()) ||
        !cJSON_AddNumberToObject(request.get(), "limit", 3) ||
        !cJSON_AddStringToObject(request.get(), "origin", "xiaozhi-esp32")) {
        return std::unexpected("Could not create Firecrawl request");
    }
    auto response =
        PostSearch("Firecrawl", "https://api.firecrawl.dev/v2/search", key, request.get(), true);
    if (!response) {
        return std::unexpected(std::move(response.error()));
    }
    auto result = FormatFirecrawlSearchResults(*response, query);
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return std::move(*result);
}

void SetTavilyToolEnabled(McpServer& server, bool enabled) {
    if (!enabled) {
        server.RemoveTool(kTavilyToolName);
        return;
    }
    server.AddTool(
        kTavilyToolName,
        "Search the web from this device using the configured Tavily account. "
        "Provide a concise search query. Returns an answer and source URLs with snippets.",
        PropertyList({Property("query", kPropertyTypeString).SetMaxLength(400)}), SearchTavily);
}

void SetFirecrawlToolEnabled(McpServer& server, bool enabled) {
    if (!enabled) {
        server.RemoveTool(kFirecrawlToolName);
        return;
    }
    server.AddTool(kFirecrawlToolName,
                   "Search the web from this device using the configured Firecrawl account. "
                   "Provide a concise search query. Returns source URLs with snippets.",
                   PropertyList({Property("query", kPropertyTypeString).SetMaxLength(400)}),
                   SearchFirecrawl);
}

}  // namespace

bool McpTools::HasTavilyApiKey() {
    return !LoadApiKey(kTavilyApiKeyNvsKey, kTavilyApiKeyMaxLength).empty();
}

esp_err_t McpTools::SaveTavilyApiKey(const std::string& key) {
    if (!IsValidApiKey(key, kTavilyApiKeyMaxLength)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool was_configured = HasTavilyApiKey();
    const bool configured = !key.empty();
    auto result = StoreApiKey(kTavilyApiKeyNvsKey, key);
    if (result == ESP_OK && was_configured != configured) {
        SetTavilyToolEnabled(McpServer::GetInstance(), configured);
    }
    return result;
}

bool McpTools::HasFirecrawlApiKey() {
    return !LoadApiKey(kFirecrawlApiKeyNvsKey, kFirecrawlApiKeyMaxLength).empty();
}

esp_err_t McpTools::SaveFirecrawlApiKey(const std::string& key) {
    if (!IsValidApiKey(key, kFirecrawlApiKeyMaxLength)) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool was_configured = HasFirecrawlApiKey();
    const bool configured = !key.empty();
    auto result = StoreApiKey(kFirecrawlApiKeyNvsKey, key);
    if (result == ESP_OK && was_configured != configured) {
        SetFirecrawlToolEnabled(McpServer::GetInstance(), configured);
    }
    return result;
}

void McpServer::AddCommonTools() {
    // *Important* To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // **重要** 为了提升响应速度，我们把常用的工具放在前面，利用 prompt cache 的特性。

    // Backup the original tools list and restore it after adding the common tools.
    decltype(tools_) original_tools;
    {
        std::lock_guard lock(tools_mutex_);
        original_tools.swap(tools_);
    }
    auto& board = Board::GetInstance();

    // Do not add custom tools here.
    // Custom tools must be added in the board's InitializeTools function.

    AddTool("self.get_device_status",
            "Provides the real-time information of the device, including the current status of the "
            "audio speaker, screen, battery, network, and why the device last restarted.\n"
            "Use this tool for: \n"
            "1. Answering questions about current condition (e.g. what is the current volume of "
            "the audio speaker?)\n"
            "2. Answering why the device rebooted or restarted - whether it was powered on, "
            "reset by its button, or crashed. This is about the device, not about the "
            "conversation.\n"
            "3. As the first step to control the device (e.g. turn up / down the volume of "
            "the audio speaker, etc.)",
            PropertyList(), [&board](const PropertyList& properties) -> ReturnValue {
                return board.GetDeviceStatusJson();
            });

    AddTool("self.audio_speaker.set_volume",
            "Set the volume of the audio speaker. If the current volume is unknown, you must call "
            "`self.get_device_status` tool first and then call this tool.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [&board](const PropertyList& properties) -> ReturnValue {
                auto codec = board.GetAudioCodec();
                codec->SetOutputVolume(properties["volume"].value<int>());
                return true;
            });

    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness",
                "设置屏幕亮度或开关屏幕（传 0 表示息屏/关掉屏幕，传 1-100 为正常亮度；"
                "当用户说关掉屏幕、息屏、熄屏听书时传 0；说打开屏幕、亮屏时传 75）。",
                PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                [backlight](const PropertyList& properties) -> ReturnValue {
                    uint8_t brightness =
                        static_cast<uint8_t>(properties["brightness"].value<int>());
                    if (brightness == 0) {
                        Application::GetInstance().Schedule([]() {
                            Application::GetInstance().SetScreenOff(true);
                        });
                    } else {
                        backlight->SetBrightness(brightness, true);
                        Application::GetInstance().Schedule([]() {
                            Application::GetInstance().WakeScreen();
                        });
                    }
                    return true;
                });

        AddTool("self.screen.set_timeout",
                "设置无操作自动息屏的时间（分钟），断电重启也会记住。\n"
                "Args:\n"
                "  `minutes`: 多少分钟无操作后自动息屏（1-1440）；传 0 表示关闭自动息屏、屏幕常亮。",
                PropertyList({Property("minutes", kPropertyTypeInteger, 0, 1440)}),
                [](const PropertyList& properties) -> ReturnValue {
                    int minutes = properties["minutes"].value<int>();
                    return Application::GetInstance().SetScreenTimeout(minutes);
                });
    }

#ifdef HAVE_LVGL
    auto display = board.GetDisplay();
    if (display && display->GetTheme() != nullptr) {
        AddTool("self.screen.set_theme",
                "Set the theme of the screen. The theme can be `light` or `dark`.",
                PropertyList({Property("theme", kPropertyTypeString)}),
                [display](const PropertyList& properties) -> ReturnValue {
                    auto theme_name = properties["theme"].value<std::string>();
                    auto& theme_manager = LvglThemeManager::GetInstance();
                    auto theme = theme_manager.GetTheme(theme_name);
                    if (theme != nullptr) {
                        display->SetTheme(theme);
                        return true;
                    }
                    return false;
                });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
                "Always remember you have a camera. If the user asks you to see something, use "
                "this tool to take a photo and then explain it.\n"
                "Args:\n"
                "  `question`: The question that you want to ask about the photo.\n"
                "Return:\n"
                "  A JSON object that provides the photo information.",
                PropertyList({Property("question", kPropertyTypeString)}),
                [](const PropertyList& properties, const McpRequestContext& context) -> ToolResult {
                    auto camera = Board::GetInstance().GetCamera();
                    if (camera == nullptr) {
                        return std::unexpected("Camera unavailable");
                    }
                    // Lower the priority to do the camera capture
                    TaskPriorityReset priority_reset(1);

                    if (!camera->Capture()) {
                        return std::unexpected("Failed to capture photo");
                    }
                    auto question = properties["question"].value<std::string>();
                    auto result = context.vision ? camera->Explain(question, context.vision->url,
                                                                   context.vision->token)
                                                 : camera->Explain(question);
                    if (!result) {
                        return std::unexpected(std::move(result.error()));
                    }
                    return std::move(*result);
                });
    }
#endif

    if (McpTools::HasTavilyApiKey()) {
        SetTavilyToolEnabled(*this, true);
    }
    if (McpTools::HasFirecrawlApiKey()) {
        SetFirecrawlToolEnabled(*this, true);
    }

    // === 自定义 SD 卡小说朗读工具 ===
    AddTool("self.novel.list",
            "列出 SD 卡里所有可朗读的 txt 小说文件名。当用户问有哪些小说或不确定书名时先调用此工具。",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                return SdNovelManager::GetInstance().ListNovels();
            });

    AddTool("self.novel.read",
            "从 SD 卡读取并朗读指定小说（默认从上次书签继续，支持直接跳转到指定章节）。\n"
            "Args:\n"
            "  `filename`: 小说文件名或书名关键词（如不明确先调用 self.novel.list 查询）。\n"
            "  `mode`: 朗读模式。默认 1（模式一：自动连播并自动翻页）；仅当用户明确要求单页朗读/手动翻页/模式二时传 2。\n"
            "  `chapter`: 可选，用户要求跳到指定章节时填写（如 \"第25章\"、\"第二十五回\"、\"序章\" 或章节标题关键词）；不跳转传空字符串 \"\"。\n"
            "重要：拿到正文后，必须严格逐字朗读，不要总结、不要评价、不要增删字词。",
            PropertyList({
                Property("filename", kPropertyTypeString),
                Property("mode", kPropertyTypeInteger, 1, 1, 2),
                Property("chapter", kPropertyTypeString, std::string(""))
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto filename = properties["filename"].value<std::string>();
                int mode = properties["mode"].value<int>();
                auto chapter = properties["chapter"].value<std::string>();

                // 进入听书前先释放音乐播放器和股票卡片，确保功能互斥不抢屏
                MusicPlayer::GetInstance().Stop();
                StockAssistant::GetInstance().ClearCard();

                auto& mgr = SdNovelManager::GetInstance();
                std::string resolved = mgr.ResolveFilename(filename);

                if (!chapter.empty()) {
                    std::string matched;
                    std::string err;
                    if (!mgr.JumpToChapter(resolved, chapter, matched, err)) {
                        mgr.StopReading(true);
                        return err;
                    }
                }

                mgr.SetAutoRead(mode == 1, resolved);
                std::string text = mgr.ReadNextPage(resolved, true);
                return "【请严格逐字朗读以下正文，不要添加任何开场白或点评】\n" + text;
            });

    AddTool("self.novel.next_page",
            "继续朗读当前小说的下一页（从上次停下的进度继续）。拿到正文后必须严格逐字朗读，不要点评。",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                auto& mgr = SdNovelManager::GetInstance();
                auto book = mgr.GetCurrentBook();
                if (book.empty()) {
                    return "当前没有正在读的小说，请先调用 self.novel.list 查看书单并选择一本。";
                }
                MusicPlayer::GetInstance().Stop();
                StockAssistant::GetInstance().ClearCard();
                mgr.ResumeAutoReadIfPreferred();
                std::string text = mgr.ReadNextPage(book, true);
                return "【请严格逐字朗读以下正文，不要添加任何开场白或点评】\n" + text;
            });

    AddTool("self.novel.stop",
            "停止自动连播小说并退出小说全屏阅读界面。当用户说暂停、别读了、停止听书时调用。",
            PropertyList(),
            [](const PropertyList& properties) -> ReturnValue {
                SdNovelManager::GetInstance().StopReading(true);
                return "已停止朗读，当前阅读进度已自动保存。";
            });

    // === 自定义免会员在线音乐 + SD 卡本地放歌工具 ===
    AddTool("self.music.play_song",
            "搜索并播放音乐（优先匹配 SD 卡本地歌曲，否则在线免会员播放）。支持单曲循环。\n"
            "Args:\n"
            "  `song_name`: 歌曲名称。\n"
            "  `artist`: 歌手名称（尽量填，不知道就传空字符串）。\n"
            "  `index`: 搜索结果序号（默认1；用户说换下一个版本/第2个时传2、3等）。\n"
            "  `loop`: 是否单曲循环（用户说单曲循环、循环播放这首歌时传 true，否则默认 false）。",
            PropertyList({
                Property("song_name", kPropertyTypeString),
                Property("artist", kPropertyTypeString, ""),
                Property("index", kPropertyTypeInteger, 1, 1, 10),
                Property("loop", kPropertyTypeBoolean, false)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                SdNovelManager::GetInstance().StopReading(true);
                StockAssistant::GetInstance().ClearCard();
                auto song = properties["song_name"].value<std::string>();
                auto artist = properties["artist"].value<std::string>();
                int index = properties["index"].value<int>();
                bool loop = properties["loop"].value<bool>();
                return MusicPlayer::GetInstance().PlayOnline(song, artist, index, loop);
            });

    AddTool("self.music.favorites",
            "管理本地音乐收藏夹（支持收藏当前歌、查看、列表循环播放、删除）。\n"
            "Args:\n"
            "  `action`: 可选值 'add'(收藏当前歌), 'list'(查看列表), 'play_loop'(列表循环播放), 'remove'(删除)。\n"
            "  `song_name`: 仅在 remove 时填写要删除的歌名，其余传空字符串。",
            PropertyList({
                Property("action", kPropertyTypeString),
                Property("song_name", kPropertyTypeString, "")
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto action = properties["action"].value<std::string>();
                if (action == "play_loop") {
                    SdNovelManager::GetInstance().StopReading(true);
                    StockAssistant::GetInstance().ClearCard();
                }
                return MusicPlayer::GetInstance().ManageFavorites(
                    action,
                    properties["song_name"].value<std::string>());
            });

    AddTool("self.music.list_local",
         "列出 SD 卡里所有本地 MP3 歌曲。",
         PropertyList(),
         [](const PropertyList& properties) -> ReturnValue {
             return MusicPlayer::GetInstance().ListLocalSongs();
         });

    AddTool("self.music.play_local",
         "播放 SD 卡里的本地 MP3 歌曲（支持单曲循环）。\n"
         "Args:\n"
         "  `filename`: 完整文件名（带 .mp3 后缀，不确定先调用 self.music.list_local 查询）。\n"
         "  `loop`: 是否单曲循环（用户要求单曲循环时传 true，默认 false）。",
         PropertyList({
             Property("filename", kPropertyTypeString),
             Property("loop", kPropertyTypeBoolean, false)
         }),
         [](const PropertyList& properties) -> ReturnValue {
             SdNovelManager::GetInstance().StopReading(true);
             StockAssistant::GetInstance().ClearCard();
             return MusicPlayer::GetInstance().PlayLocal(
                 properties["filename"].value<std::string>(),
                 properties["loop"].value<bool>());
         });

    AddTool("self.music.stop",
         "停止当前正在播放的在线或本地音乐。",
         PropertyList(),
         [](const PropertyList& properties) -> ReturnValue {
             MusicPlayer::GetInstance().Stop();
             return "已停止播放音乐。";
         });

    // === 本地真闹钟 + 定时深度睡眠工具 ===
 AddTool("self.alarm.set_countdown",
         "设置一个本地倒计时闹钟（断网也能准时响）。\n"
         "Args:\n  `minutes`: 多少分钟后响铃。\n  `label`: 提醒事项。",
         PropertyList({
             Property("minutes", kPropertyTypeInteger, 1, 1440),
             Property("label", kPropertyTypeString, "时间到了")
         }),
         [](const PropertyList& properties) -> ReturnValue {
             return AlarmManager::GetInstance().SetCountdown(
                 properties["minutes"].value<int>(),
                 properties["label"].value<std::string>());
         });

 AddTool("self.alarm.set_time",
         "设置一个指定时间点的本地闹钟（24小时制，断网也能准时响）。\n"
         "Args:\n  `hour`: 小时(0-23)。\n  `minute`: 分钟(0-59)。\n  `label`: 提醒事项。",
         PropertyList({
             Property("hour", kPropertyTypeInteger, 0, 23),
             Property("minute", kPropertyTypeInteger, 0, 59),
             Property("label", kPropertyTypeString, "闹钟时间到了")
         }),
         [](const PropertyList& properties) -> ReturnValue {
             return AlarmManager::GetInstance().SetTimeAlarm(
                 properties["hour"].value<int>(),
                 properties["minute"].value<int>(),
                 properties["label"].value<std::string>());
         });

 AddTool("self.alarm.list",
         "查询当前已设置的所有本地闹钟。",
         PropertyList(),
         [](const PropertyList& properties) -> ReturnValue {
             return AlarmManager::GetInstance().ListAlarms();
         });

 AddTool("self.alarm.clear",
         "清空/取消所有本地闹钟。",
         PropertyList(),
         [](const PropertyList& properties) -> ReturnValue {
             return AlarmManager::GetInstance().ClearAlarms();
         });

AddTool("self.alarm.set_ringtone",
            "设置或更换本地闹钟铃声（可选 SD 卡里的 MP3 歌曲，或恢复默认清脆提示音）。\n"
            "Args:\n"
            "  `filename`: SD 卡里的歌名或文件名（如 '晴天' 或 '晴天.mp3'）；想恢复默认清脆提示音则传 'default'。",
            PropertyList({
                Property("filename", kPropertyTypeString)
            }),
            [](const PropertyList& properties) -> ReturnValue {
                return AlarmManager::GetInstance().SetRingtone(
                    properties["filename"].value<std::string>());
            });

 AddTool("self.power.set_sleep_schedule",
         "设置每天定时深度睡眠省电时段（休眠期间如有闹钟会自动提前醒来）。\n"
         "Args:\n  `enable`: 是否开启。\n  `start_hour`: 开始小时(0-23)。\n  `start_minute`: 开始分钟(0-59)。\n  `end_hour`: 结束小时(0-23)。\n  `end_minute`: 结束分钟(0-59)。",
         PropertyList({
             Property("enable", kPropertyTypeBoolean),
             Property("start_hour", kPropertyTypeInteger, 1, 0, 23),
             Property("start_minute", kPropertyTypeInteger, 0, 0, 59),
             Property("end_hour", kPropertyTypeInteger, 8, 0, 23),
             Property("end_minute", kPropertyTypeInteger, 30, 0, 59)
         }),
         [](const PropertyList& properties) -> ReturnValue {
             return AlarmManager::GetInstance().SetSleepSchedule(
                 properties["enable"].value<bool>(),
                 properties["start_hour"].value<int>(),
                 properties["start_minute"].value<int>(),
                 properties["end_hour"].value<int>(),
                 properties["end_minute"].value<int>());
         });

AddTool("self.astro.get_transit",
        "本地离线计算精确回归黄道行运星历，并动态比对本命盘紧相位。\n"
        "Args:\n"
        "  `mode`: \"day\" 查每日运势与紧相位，\"month\" 查每月天象汇总，\"natal\" 查某人本命星盘。\n"
        "  `date`: 目标日期；day 传 YYYY-MM-DD，month 传 YYYY-MM，查今天/本月传空字符串 \"\"。\n"
        "  `birth`: 可选，临时算别人时传入对方出生时间（YYYY-MM-DD 或 YYYY-MM-DD HH:MM，北京时间）；查默认主人时留空 \"\"。\n"
        "  `city`: 可选，临时算别人时传入对方出生城市（如 \"上海\"）；查默认主人时留空 \"\"。",
        PropertyList({Property("mode", kPropertyTypeString, std::string("day")),
                      Property("date", kPropertyTypeString, std::string("")),
                      Property("birth", kPropertyTypeString, std::string("")),
                      Property("city", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& properties) -> ReturnValue {
            std::string mode = properties["mode"].value<std::string>();
            std::string date = properties["date"].value<std::string>();
            std::string birth = properties["birth"].value<std::string>();
            std::string city = properties["city"].value<std::string>();

            astro::BirthProfile profile;
            if (!birth.empty()) {
                profile.birth_dt = birth;
                profile.city = city;
            } else {
                Settings settings("astro", false);
                profile.birth_dt = settings.GetString("birth_dt");
                profile.city = settings.GetString("city");
                if (profile.birth_dt.empty()) {
                    profile.birth_dt = "1996-08-21 14:52";
                    profile.city = "杭州";
                }
            }

            if (mode == "natal") {
                return astro::GetNatalSummary(profile);
            }
            if (mode == "month") {
                return astro::GetMonthlyTransit(date, profile);
            }
            return astro::GetDailyTransit(date, profile);
        });

AddTool("self.astro.set_profile",
        "修改并永久保存设备默认主人的星盘出生档案（换人使用时调用）。\n"
        "Args:\n"
        "  `birth`: 出生日期时间（北京时间），格式 YYYY-MM-DD 或 YYYY-MM-DD HH:MM（带精确时刻可算月亮与上升）。\n"
        "  `city`: 可选出生城市名（如 \"杭州\"、\"北京\"、\"上海\"），用于计算上升点与天顶。",
        PropertyList({Property("birth", kPropertyTypeString),
                      Property("city", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& properties) -> ReturnValue {
            std::string birth = properties["birth"].value<std::string>();
            std::string city = properties["city"].value<std::string>();
            if (!astro::ValidateBirthDateTime(birth)) {
                return "出生日期格式不对，请提供 YYYY-MM-DD 或 YYYY-MM-DD HH:MM（支持 1900-2050 年）。";
            }
            Settings settings("astro", true);
            settings.SetString("birth_dt", birth);
            settings.SetString("city", city);
            astro::BirthProfile profile{birth, city};
            return "已更新默认主人星盘档案。\n" + astro::GetNatalSummary(profile);
        });
    
    // Restore the original tools list to the end of the tools list
    std::lock_guard lock(tools_mutex_);
    tools_.insert(tools_.end(), std::make_move_iterator(original_tools.begin()),
                  std::make_move_iterator(original_tools.end()));
}

void McpServer::AddUserOnlyTools() {
    // System tools
    AddUserOnlyTool("self.get_system_info", "Get the system information", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& board = Board::GetInstance();
                        return board.GetSystemInfoJson();
                    });

    AddUserOnlyTool("self.reboot", "Reboot the system", PropertyList(),
                    [this](const PropertyList& properties) -> ReturnValue {
                        auto& app = Application::GetInstance();
                        app.Schedule([&app]() {
                            ESP_LOGW(TAG, "User requested reboot");
                            vTaskDelay(pdMS_TO_TICKS(1000));

                            app.Reboot();
                        });
                        return true;
                    });

    // Firmware upgrade
    AddUserOnlyTool(
        "self.upgrade_firmware",
        "Upgrade firmware from a specific URL. This will download and install the firmware, then "
        "reboot the device.",
        PropertyList({Property("url", kPropertyTypeString,
                               "The URL of the firmware binary file to download and install")}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto url = properties["url"].value<std::string>();
            ESP_LOGI(TAG, "User requested firmware upgrade from URL: %s", url.c_str());

            auto& app = Application::GetInstance();
            app.Schedule([url, &app]() {
                bool success = app.UpgradeFirmware(url);
                if (!success) {
                    ESP_LOGE(TAG, "Firmware upgrade failed");
                }
            });

            return true;
        });

    // Display control
#ifdef HAVE_LVGL
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr && display->SupportsGuiOperations()) {
        AddUserOnlyTool("self.screen.get_info",
                        "Information about the screen, including width, height, etc.",
                        PropertyList(), [display](const PropertyList& properties) -> ReturnValue {
                            cJSON* json = cJSON_CreateObject();
                            cJSON_AddNumberToObject(json, "width", display->width());
                            cJSON_AddNumberToObject(json, "height", display->height());
                            cJSON_AddBoolToObject(json, "monochrome", display->IsMonochrome());
                            return json;
                        });

#if CONFIG_LV_USE_SNAPSHOT
        AddUserOnlyTool(
            "self.screen.snapshot", "Snapshot the screen and upload it to a specific URL",
            PropertyList({Property("url", kPropertyTypeString),
                          Property("quality", kPropertyTypeInteger, 80, 1, 100)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto quality = properties["quality"].value<int>();

                std::string jpeg_data;
                if (!display->SnapshotToJpeg(jpeg_data, quality)) {
                    return std::unexpected("Failed to snapshot screen");
                }

                ESP_LOGI(TAG, "Upload snapshot %u bytes to %s", jpeg_data.size(), url.c_str());

                // 构造multipart/form-data请求体
                std::string boundary = "----ESP32_SCREEN_SNAPSHOT_BOUNDARY";

                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
                http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
                if (auto opened = http->Open("POST", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto write_or_fail = [&http](const char* data,
                                             size_t size) -> std::optional<std::string> {
                    if (auto written = http->Write(data, size); !written) {
                        return written.error().ToString();
                    }
                    return std::nullopt;
                };
                {
                    // 文件字段头部
                    std::string file_header;
                    file_header += "--" + boundary + "\r\n";
                    file_header +=
                        "Content-Disposition: form-data; name=\"file\"; "
                        "filename=\"screenshot.jpg\"\r\n";
                    file_header += "Content-Type: image/jpeg\r\n";
                    file_header += "\r\n";
                    if (auto error = write_or_fail(file_header.c_str(), file_header.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }

                // JPEG数据
                if (auto error = write_or_fail((const char*)jpeg_data.data(), jpeg_data.size());
                    error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                {
                    // multipart尾部
                    std::string multipart_footer;
                    multipart_footer += "\r\n--" + boundary + "--\r\n";
                    if (auto error =
                            write_or_fail(multipart_footer.c_str(), multipart_footer.size());
                        error) {
                        http->Close();
                        return std::unexpected("Failed to upload screenshot: " + *error);
                    }
                }
                if (auto error = write_or_fail("", 0); error) {
                    http->Close();
                    return std::unexpected("Failed to upload screenshot: " + *error);
                }

                auto upload_status = http->GetStatusCode();
                if (!upload_status) {
                    return std::unexpected(upload_status.error().ToString());
                }
                if (*upload_status != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*upload_status));
                }
                std::string result = http->ReadAll();
                http->Close();
                ESP_LOGI(TAG, "Snapshot screen result: %s", result.c_str());
                return true;
            });

        AddUserOnlyTool(
            "self.screen.preview_image", "Preview an image on the screen",
            PropertyList({Property("url", kPropertyTypeString)}),
            [display](const PropertyList& properties) -> ToolResult {
                auto url = properties["url"].value<std::string>();
                auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);

                if (auto opened = http->Open("GET", url); !opened) {
                    return std::unexpected("Failed to open URL: " + url + " (" +
                                           opened.error().ToString() + ")");
                }
                auto status_code = http->GetStatusCode();
                if (!status_code) {
                    return std::unexpected(status_code.error().ToString());
                }
                if (*status_code != 200) {
                    return std::unexpected("Unexpected status code: " +
                                           std::to_string(*status_code));
                }

                size_t content_length = http->GetBodyLength();
                using BufferPtr = std::unique_ptr<char, decltype(&heap_caps_free)>;
                BufferPtr data(
                    static_cast<char*>(heap_caps_malloc(content_length, MALLOC_CAP_8BIT)),
                    heap_caps_free);
                if (data == nullptr) {
                    return std::unexpected("Failed to allocate memory for image: " + url);
                }
                size_t total_read = 0;
                while (total_read < content_length) {
                    auto ret = http->Read(data.get() + total_read, content_length - total_read);
                    if (!ret) {
                        return std::unexpected("Failed to download image: " + url);
                    }
                    if (*ret == 0) {
                        break;
                    }
                    total_read += *ret;
                }
                http->Close();

                auto image = std::make_unique<LvglAllocatedImage>(data.release(), total_read);
                if (!image->IsValid()) {
                    return std::unexpected("Downloaded image is invalid: " + url);
                }
                display->SetPreviewImage(std::move(image));
                return true;
            });
#endif  // CONFIG_LV_USE_SNAPSHOT
    }
#endif  // HAVE_LVGL

    // Assets download url (always registered — Settings storage works regardless of partition
    // layout)
    AddUserOnlyTool("self.assets.set_download_url", "Set the download url for the assets",
                    PropertyList({Property("url", kPropertyTypeString)}),
                    [](const PropertyList& properties) -> ReturnValue {
                        auto url = properties["url"].value<std::string>();
                        Settings settings("assets", true);
                        settings.SetString("download_url", url);
                        return true;
                    });
}
