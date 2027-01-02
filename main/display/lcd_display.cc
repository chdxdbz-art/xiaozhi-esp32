#include "lcd_display.h"
#include "assets/lang_config.h"
#include "gif/lvgl_gif.h"
#include "lvgl_theme.h"
#include "settings.h"

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_psram.h>
#include <material_symbols.h>
#include <noto_emoji.h>
#include <src/misc/cache/lv_cache.h>
#include <algorithm>
#include <cstring>
#include <vector>

#include "application.h"
#include "board.h"
#include "music_player.h"
#include "sd_novel_manager.h"

#define TAG "LcdDisplay"

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_material_symbols_30_4);
LV_FONT_DECLARE(font_noto_emoji_30_4);

namespace {

bool IsHiddenToolCodeMessage(const char* content) {
    if (content == nullptr) return false;
    const char* p = content;
    while (*p == ' ') ++p;
    return p[0] == '%' &&
           (p[1] == ' ' || (p[1] >= 'a' && p[1] <= 'z') || (p[1] >= 'A' && p[1] <= 'Z'));
}

lv_color_t NovelFooterColor(const Theme* theme) {
    if (theme != nullptr && theme->name() == "light") {
        return lv_color_hex(0x616161);
    }
    return lv_color_hex(0x9E9E9E);
}

lv_color_t NovelDividerColor(const Theme* theme) {
    if (theme != nullptr && theme->name() == "light") {
        return lv_color_hex(0xCCCCCC);
    }
    return lv_color_hex(0x3A3A3A);
}

}  // namespace

void LcdDisplay::InitializeLcdThemes() {
    auto text_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_TEXT_FONT);
    auto icon_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_ICON_FONT);
    auto large_icon_font = std::make_shared<LvglBuiltInFont>(&font_material_symbols_30_4);
    auto emoji_font = std::make_shared<LvglBuiltInFont>(&font_noto_emoji_30_4);

    // light theme
    auto light_theme = new LvglTheme("light");
    light_theme->set_background_color(lv_color_hex(0xFFFFFF));
    light_theme->set_text_color(lv_color_hex(0x000000));
    light_theme->set_chat_background_color(lv_color_hex(0xE0E0E0));
    light_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    light_theme->set_assistant_bubble_color(lv_color_hex(0xDDDDDD));
    light_theme->set_system_bubble_color(lv_color_hex(0xFFFFFF));
    light_theme->set_system_text_color(lv_color_hex(0x000000));
    light_theme->set_border_color(lv_color_hex(0x000000));
    light_theme->set_low_battery_color(lv_color_hex(0x000000));
    light_theme->set_text_font(text_font);
    light_theme->set_icon_font(icon_font);
    light_theme->set_large_icon_font(large_icon_font);
    light_theme->set_emoji_font(emoji_font);

    // dark theme
    auto dark_theme = new LvglTheme("dark");
    dark_theme->set_background_color(lv_color_hex(0x000000));
    dark_theme->set_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_chat_background_color(lv_color_hex(0x1F1F1F));
    dark_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    dark_theme->set_assistant_bubble_color(lv_color_hex(0x222222));
    dark_theme->set_system_bubble_color(lv_color_hex(0x000000));
    dark_theme->set_system_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_border_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_low_battery_color(lv_color_hex(0xFF0000));
    dark_theme->set_text_font(text_font);
    dark_theme->set_icon_font(icon_font);
    dark_theme->set_large_icon_font(large_icon_font);
    dark_theme->set_emoji_font(emoji_font);

    auto& theme_manager = LvglThemeManager::GetInstance();
    theme_manager.RegisterTheme("light", light_theme);
    theme_manager.RegisterTheme("dark", dark_theme);
}

LcdDisplay::LcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                       int height)
    : panel_io_(panel_io), panel_(panel) {
    width_ = width;
    height_ = height;

    // Initialize LCD themes
    InitializeLcdThemes();

    // Load theme from settings (默认暗色主题，黑底配正色表情最协调)
    Settings settings("display", false);
    std::string theme_name = settings.GetString("theme", "dark");
    current_theme_ = LvglThemeManager::GetInstance().GetTheme(theme_name);

    // Create a timer to hide the preview image
    esp_timer_create_args_t preview_timer_args = {
        .callback =
            [](void* arg) {
                if (MusicPlayer::GetInstance().IsPlaying()) {
                    return;  // 放歌期间保持歌曲封面常亮
                }
                LcdDisplay* display = static_cast<LcdDisplay*>(arg);
                display->SetPreviewImage(nullptr);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "preview_timer",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&preview_timer_args, &preview_timer_);
}

SpiLcdDisplay::SpiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                             int width, int height, int offset_x, int offset_y, bool mirror_x,
                             bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    // draw black
    std::vector<uint16_t> buffer(width_, 0x0000);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    // Set the display to on
    ESP_LOGI(TAG, "Turning display on");
    {
        esp_err_t __err = esp_lcd_panel_disp_on_off(panel_, true);
        if (__err == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Panel does not support disp_on_off; assuming ON");
        } else {
            ESP_ERROR_CHECK(__err);
        }
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

#if CONFIG_SPIRAM
    // lv image cache, currently only PNG is supported
    size_t psram_size_mb = esp_psram_get_size() / 1024 / 1024;
    if (psram_size_mb >= 8) {
#if CONFIG_LV_USE_BUILTIN_MALLOC
        const size_t extra_total = 2560 * 1024;
        const size_t chunk_size = LV_MEM_SIZE;
        size_t added = 0;
        while (added < extra_total) {
            size_t this_chunk = extra_total - added;
            if (this_chunk > chunk_size) {
                this_chunk = chunk_size;
            }
            void* pool = heap_caps_malloc(this_chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (pool == nullptr || lv_mem_add_pool(pool, this_chunk) == nullptr) {
                if (pool != nullptr) {
                    heap_caps_free(pool);
                }
                ESP_LOGE(TAG, "Failed to add %uKB LVGL PSRAM pool (added %uKB)",
                         (unsigned)(this_chunk / 1024), (unsigned)(added / 1024));
                break;
            }
            added += this_chunk;
        }
        if (added == extra_total) {
            ESP_LOGI(TAG, "Added %uKB LVGL pool in PSRAM", (unsigned)(added / 1024));
        }
#endif
        lv_image_cache_resize(2 * 1024 * 1024, true);
        ESP_LOGI(TAG, "Use 2MB of PSRAM for image cache");
    } else if (psram_size_mb >= 2) {
        lv_image_cache_resize(512 * 1024, true);
        ESP_LOGI(TAG, "Use 512KB of PSRAM for image cache");
    }
#endif

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.task_stack = 10240;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 20),
        .double_buffer = false,
        .trans_size = 0,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags =
            {
                .buff_dma = 1,
                .buff_spiram = 0,
                .sw_rotate = 0,
                .swap_bytes = 1,
                .full_refresh = 0,
                .direct_mode = 0,
            },
    };

    display_ = lvgl_port_add_disp(&display_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

// RGB LCD implementation
RgbLcdDisplay::RgbLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                             int width, int height, int offset_x, int offset_y, bool mirror_x,
                             bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    std::vector<uint16_t> buffer(width_, 0xFFFF);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.timer_period_ms = 50;
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .buffer_size = static_cast<uint32_t>(width_ * 20),
        .double_buffer = true,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = 1,
                .swap_bytes = 0,
                .full_refresh = 1,
                .direct_mode = 1,
            },
    };

    const lvgl_port_display_rgb_cfg_t rgb_cfg = {.flags = {
                                                     .bb_mode = true,
                                                     .avoid_tearing = true,
                                                 }};

    display_ = lvgl_port_add_disp_rgb(&display_cfg, &rgb_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add RGB display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

MipiLcdDisplay::MipiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                               int width, int height, int offset_x, int offset_y, bool mirror_x,
                               bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = panel_io,
        .panel_handle = panel,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 50),
        .double_buffer = false,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = true,
                .buff_spiram = false,
                .sw_rotate = true,
            },
    };

    const lvgl_port_display_dsi_cfg_t dpi_cfg = {.flags = {
                                                     .avoid_tearing = false,
                                                 }};
    display_ = lvgl_port_add_disp_dsi(&disp_cfg, &dpi_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

LcdDisplay::~LcdDisplay() {
    SetPreviewImage(nullptr);

    if (gif_controller_) {
        gif_controller_->Stop();
        if (emoji_image_ != nullptr) {
            lv_image_set_src(emoji_image_, nullptr);
        }
        if (gif_controller_->image_dsc() != nullptr) {
            lv_image_cache_drop(gif_controller_->image_dsc());
        }
        gif_controller_.reset();
    }

    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
        esp_timer_delete(preview_timer_);
    }

    if (novel_panel_ != nullptr) {
        lv_obj_del(novel_panel_);
        novel_panel_ = nullptr;
        novel_body_label_ = nullptr;
        novel_divider_ = nullptr;
        novel_footer_label_ = nullptr;
    }
    if (preview_image_ != nullptr) {
        lv_obj_del(preview_image_);
    }
    if (chat_message_label_ != nullptr) {
        lv_obj_del(chat_message_label_);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_del(emoji_label_);
    }
    if (emoji_image_ != nullptr) {
        lv_obj_del(emoji_image_);
    }
    if (emoji_box_ != nullptr) {
        lv_obj_del(emoji_box_);
    }
    if (content_ != nullptr) {
        lv_obj_del(content_);
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_del(bottom_bar_);
    }
    if (status_bar_ != nullptr) {
        lv_obj_del(status_bar_);
    }
    if (top_bar_ != nullptr) {
        lv_obj_del(top_bar_);
    }
    if (side_bar_ != nullptr) {
        lv_obj_del(side_bar_);
    }
    if (container_ != nullptr) {
        lv_obj_del(container_);
    }
    if (display_ != nullptr) {
        lv_display_delete(display_);
    }

    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
    }
    if (panel_io_ != nullptr) {
        esp_lcd_panel_io_del(panel_io_);
    }
}

bool LcdDisplay::Lock(int timeout_ms) { return lvgl_port_lock(timeout_ms); }

void LcdDisplay::Unlock() { lvgl_port_unlock(); }

void LcdDisplay::SetupNovelOverlay(lv_obj_t* screen) {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();

    constexpr int kFooterScale = 205;  // 205 / 256 ~= 0.80x
    const int top_offset = text_font->line_height + lvgl_theme->spacing(4) + 2;
    const int panel_h = std::max<int>(80, height_ - top_offset);
    const int footer_h = std::max<int>(22, static_cast<int>((text_font->line_height * kFooterScale) / 256 + 6));
    const int body_h = std::max<int>(40, panel_h - footer_h - 6);

    novel_panel_ = lv_obj_create(screen);
    lv_obj_set_pos(novel_panel_, 0, top_offset);
    lv_obj_set_size(novel_panel_, width_, panel_h);
    lv_obj_set_style_radius(novel_panel_, 0, 0);
    lv_obj_set_style_border_width(novel_panel_, 0, 0);
    lv_obj_set_style_pad_all(novel_panel_, 0, 0);
    lv_obj_set_style_bg_color(novel_panel_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(novel_panel_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(novel_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(novel_panel_, LV_OBJ_FLAG_SCROLLABLE);

    // 整页正文区：继承屏幕当前正文字体，左对齐自动换行铺满屏幕
    novel_body_label_ = lv_label_create(novel_panel_);
    lv_obj_set_size(novel_body_label_, width_ - 16, body_h);
    lv_obj_align(novel_body_label_, LV_ALIGN_TOP_LEFT, 8, 2);
    lv_label_set_long_mode(novel_body_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(novel_body_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(novel_body_label_, 1, 0);
    lv_obj_set_style_text_color(novel_body_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(novel_body_label_, "");

    // 正文与左下角书名章节之间的细分隔线
    novel_divider_ = lv_obj_create(novel_panel_);
    lv_obj_set_size(novel_divider_, width_ - 16, 1);
    lv_obj_align(novel_divider_, LV_ALIGN_BOTTOM_MID, 0, -footer_h);
    lv_obj_set_style_radius(novel_divider_, 0, 0);
    lv_obj_set_style_border_width(novel_divider_, 0, 0);
    lv_obj_set_style_pad_all(novel_divider_, 0, 0);
    lv_obj_set_style_bg_color(novel_divider_, NovelDividerColor(current_theme_), 0);
    lv_obj_set_style_bg_opa(novel_divider_, LV_OPA_70, 0);

    // 左下角书名 + 章节栏（比正文小一档：约 0.80 倍缩放，浅灰护眼色，超长自动省略号）
    novel_footer_label_ = lv_label_create(novel_panel_);
    lv_obj_set_width(novel_footer_label_, ((width_ - 16) * 256) / kFooterScale);
    lv_obj_set_height(novel_footer_label_, text_font->line_height + 2);
    lv_label_set_long_mode(novel_footer_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(novel_footer_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(novel_footer_label_, NovelFooterColor(current_theme_), 0);
    lv_obj_set_style_transform_pivot_x(novel_footer_label_, 0, 0);
    lv_obj_set_style_transform_pivot_y(novel_footer_label_, LV_PCT(100), 0);
    lv_obj_set_style_transform_scale(novel_footer_label_, kFooterScale, 0);
    lv_obj_add_flag(novel_footer_label_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_align(novel_footer_label_, LV_ALIGN_BOTTOM_LEFT, 8, -3);
    lv_label_set_text(novel_footer_label_, "");

    lv_obj_add_flag(novel_panel_, LV_OBJ_FLAG_HIDDEN);
    novel_page_visible_.store(false);

    if (top_bar_ != nullptr) {
        lv_obj_move_foreground(top_bar_);
    }
    if (status_bar_ != nullptr) {
        lv_obj_move_foreground(status_bar_);
    }
    if (low_battery_popup_ != nullptr) {
        lv_obj_move_foreground(low_battery_popup_);
    }
}

void LcdDisplay::HideNovelPageLocked(bool restore_emoji) {
    if (!novel_page_visible_.load()) {
        return;
    }
    novel_page_visible_.store(false);
    if (novel_panel_ != nullptr) {
        lv_obj_add_flag(novel_panel_, LV_OBJ_FLAG_HIDDEN);
    }
    if (restore_emoji) {
        bool has_preview =
            (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
        if (emoji_box_ != nullptr && !has_preview) {
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
            const char* txt = chat_message_label_ ? lv_label_get_text(chat_message_label_) : "";
            lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, (txt && txt[0] != '\0') ? -82 : 0);
        }
        ShowEmotion();
    }
}

void LcdDisplay::ShowNovelPage(const std::string& footer, const std::string& body) {
    DisplayLockGuard lock(this);
    if (novel_panel_ == nullptr || novel_body_label_ == nullptr || novel_footer_label_ == nullptr) {
        return;
    }

    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
    }
    if (preview_image_ != nullptr) {
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        if (preview_image_cached_) {
            lv_image_set_src(preview_image_, nullptr);
            lv_image_cache_drop(preview_image_cached_->image_dsc());
            preview_image_cached_.reset();
        }
    }
    if (gif_controller_) {
        gif_controller_->Stop();
    }
    if (emoji_box_ != nullptr) {
        lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_image_ != nullptr) {
        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }

    lv_label_set_text(novel_body_label_, body.c_str());
    lv_label_set_text(novel_footer_label_, footer.c_str());
    lv_obj_remove_flag(novel_panel_, LV_OBJ_FLAG_HIDDEN);
    novel_page_visible_.store(true);
}

void LcdDisplay::HideNovelPage() {
    DisplayLockGuard lock(this);
    HideNovelPageLocked(true);
}

void LcdDisplay::ShowEmotion() {
    if (novel_page_visible_.load()) {
        return;
    }
    // 对话期间若正在放歌，暂隐封面并显示表情容器（保留 preview_image_cached_ 缓存，聊完可恢复）
    if (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN) &&
        MusicPlayer::GetInstance().IsPlaying() &&
        Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        if (emoji_box_ != nullptr) {
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (emoji_label_ != nullptr) {
        if (emotion_uses_image_) {
            lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (emoji_image_ != nullptr) {
        if (emotion_uses_image_) {
            lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (emotion_uses_image_ && gif_controller_ && !gif_controller_->IsPlaying()) {
        gif_controller_->Start();
    }
}

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
void LcdDisplay::SetupUI() {
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_row(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    top_bar_ = lv_obj_create(container_);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);

    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.8);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.8);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

    content_ = lv_obj_create(container_);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_width(content_, LV_HOR_RES);
    lv_obj_set_flex_grow(content_, 1);
    lv_obj_set_style_pad_all(content_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_bg_color(content_, lvgl_theme->chat_background_color(), 0);

    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(content_, LV_DIR_VER);
    lv_obj_set_flex_flow(content_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(content_, lvgl_theme->spacing(4), 0);

    chat_message_label_ = nullptr;

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    emoji_image_ = lv_img_create(screen);
    lv_obj_align(emoji_image_, LV_ALIGN_TOP_MID, 0,
                 text_font->line_height + lvgl_theme->spacing(8));
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    emoji_label_ = lv_label_create(screen);
    lv_obj_center(emoji_label_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(emoji_label_, MATERIAL_SYMBOLS_ROBOT_2);

    SetupNovelOverlay(screen);
}
#if CONFIG_IDF_TARGET_ESP32P4
#define MAX_MESSAGES 40
#else
#define MAX_MESSAGES 20
#endif
void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    if (IsHiddenToolCodeMessage(content)) {
        return;
    }
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!",
                 role, content);
    }
    DisplayLockGuard lock(this);
    if (novel_page_visible_.load()) {
        bool is_empty = (content == nullptr || content[0] == '\0');
        if (role != nullptr && strcmp(role, "assistant") == 0) {
            return;
        }
        if (role != nullptr && strcmp(role, "system") == 0 && is_empty) {
            return;
        }
        if (role != nullptr && strcmp(role, "user") == 0 &&
            (is_empty || strcmp(content, "读下一页") == 0)) {
            return;
        }
        HideNovelPageLocked(false);
    }
    if (content_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG,
                     "SetChatMessage('%s', '%s') failed: content_ is nullptr (SetupUI() was called "
                     "but container not created)",
                     role, content);
        }
        return;
    }

    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (child_count >= MAX_MESSAGES) {
        lv_obj_t* first_child = lv_obj_get_child(content_, 0);
        if (first_child != nullptr) {
            lv_obj_del(first_child);
            child_count = lv_obj_get_child_cnt(content_);
        }
        if (child_count > 0) {
            lv_obj_t* last_child = lv_obj_get_child(content_, child_count - 1);
            if (last_child != nullptr && lv_obj_is_valid(last_child)) {
                lv_obj_scroll_to_view_recursive(last_child, LV_ANIM_OFF);
            }
        }
    }

    if (strcmp(role, "system") == 0) {
        child_count = lv_obj_get_child_cnt(content_);
        if (child_count > 0) {
            lv_obj_t* last_container = lv_obj_get_child(content_, child_count - 1);
            if (last_container != nullptr && lv_obj_is_valid(last_container) &&
                lv_obj_get_child_cnt(last_container) > 0) {
                lv_obj_t* last_bubble = lv_obj_get_child(last_container, 0);
                if (last_bubble != nullptr && lv_obj_is_valid(last_bubble)) {
                    void* bubble_type_ptr = lv_obj_get_user_data(last_bubble);
                    if (bubble_type_ptr != nullptr &&
                        strcmp((const char*)bubble_type_ptr, "system") == 0) {
                        lv_obj_del(last_container);
                    }
                }
            }
        }
    } else {
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }

    if (strlen(content) == 0) {
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);

    lv_obj_t* msg_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(msg_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(msg_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(msg_bubble, 0, 0);
    lv_obj_set_style_pad_all(msg_bubble, lvgl_theme->spacing(4), 0);

    lv_obj_t* msg_text = lv_label_create(msg_bubble);
    lv_label_set_text(msg_text, content);

    lv_coord_t max_width = LV_HOR_RES * 85 / 100 - 16;
    lv_coord_t min_width = 20;

    lv_obj_set_width(msg_text, LV_SIZE_CONTENT);
    lv_obj_update_layout(msg_text);
    lv_coord_t text_width = lv_obj_get_width(msg_text);
    if (text_width < min_width) text_width = min_width;
    lv_coord_t bubble_width = (text_width < max_width) ? text_width : max_width;

    lv_obj_set_width(msg_text, bubble_width);
    lv_label_set_long_mode(msg_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg_bubble, bubble_width);
    lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

    if (strcmp(role, "user") == 0) {
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->user_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);
        lv_obj_set_user_data(msg_bubble, (void*)"user");
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "assistant") == 0) {
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->assistant_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);
        lv_obj_set_user_data(msg_bubble, (void*)"assistant");
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "system") == 0) {
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->system_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        lv_obj_set_style_text_color(msg_text, lvgl_theme->system_text_color(), 0);
        lv_obj_set_user_data(msg_bubble, (void*)"system");
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    }

    if (strcmp(role, "user") == 0) {
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);
        lv_obj_set_parent(msg_bubble, container);
        lv_obj_align(msg_bubble, LV_ALIGN_RIGHT_MID, -25, 0);
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else if (strcmp(role, "system") == 0) {
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);
        lv_obj_set_parent(msg_bubble, container);
        lv_obj_align(msg_bubble, LV_ALIGN_CENTER, 0, 0);
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else {
        lv_obj_align(msg_bubble, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_scroll_to_view_recursive(msg_bubble, LV_ANIM_ON);
    }

    chat_message_label_ = msg_text;
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (content_ == nullptr || image == nullptr) {
        return;
    }
    HideNovelPageLocked(false);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_obj_t* img_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(img_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(img_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(img_bubble, 0, 0);
    lv_obj_set_style_pad_all(img_bubble, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_bg_color(img_bubble, lvgl_theme->assistant_bubble_color(), 0);
    lv_obj_set_style_bg_opa(img_bubble, LV_OPA_70, 0);
    lv_obj_set_user_data(img_bubble, (void*)"image");

    lv_obj_t* preview_image = lv_image_create(img_bubble);
    lv_coord_t max_width = LV_HOR_RES * 70 / 100;
    lv_coord_t max_height = LV_VER_RES * 50 / 100;

    auto img_dsc = image->image_dsc();
    lv_coord_t img_width = img_dsc->header.w;
    lv_coord_t img_height = img_dsc->header.h;
    if (img_width == 0 || img_height == 0) {
        img_width = max_width;
        img_height = max_height;
        ESP_LOGW(TAG, "Invalid image dimensions: %ld x %ld, using default dimensions: %ld x %ld",
                 img_width, img_height, max_width, max_height);
    }

    lv_coord_t zoom_w = (max_width * 256) / img_width;
    lv_coord_t zoom_h = (max_height * 256) / img_height;
    lv_coord_t zoom = (zoom_w < zoom_h) ? zoom_w : zoom_h;
    if (zoom > 256) zoom = 256;

    lv_image_set_src(preview_image, img_dsc);
    lv_image_set_scale(preview_image, zoom);

    LvglImage* raw_image = image.release();
    lv_obj_add_event_cb(
        preview_image,
        [](lv_event_t* e) {
            LvglImage* img = (LvglImage*)lv_event_get_user_data(e);
            if (img != nullptr) {
                delete img;
            }
        },
        LV_EVENT_DELETE, (void*)raw_image);

    lv_coord_t scaled_width = (img_width * zoom) / 256;
    lv_coord_t scaled_height = (img_height * zoom) / 256;
    lv_obj_set_width(img_bubble, scaled_width + 16);
    lv_obj_set_height(img_bubble, scaled_height + 16);
    lv_obj_set_style_flex_grow(img_bubble, 0, 0);
    lv_obj_center(preview_image);
    lv_obj_align(img_bubble, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_scroll_to_view_recursive(img_bubble, LV_ANIM_ON);
}

void LcdDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (content_ == nullptr || role == nullptr || content == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(content_); ++i) {
        auto container = lv_obj_get_child(content_, i);
        auto bubble = container;
        auto bubble_role = static_cast<const char*>(lv_obj_get_user_data(bubble));
        if (bubble_role == nullptr && lv_obj_get_child_cnt(bubble) > 0) {
            bubble = lv_obj_get_child(bubble, 0);
            bubble_role = static_cast<const char*>(lv_obj_get_user_data(bubble));
        }
        if (bubble_role == nullptr || strcmp(bubble_role, role) != 0 ||
            lv_obj_get_child_cnt(bubble) == 0) {
            continue;
        }
        auto label = lv_obj_get_child(bubble, 0);
        if (strcmp(lv_label_get_text(label), content) != 0) {
            continue;
        }
        if (chat_message_label_ == label) {
            chat_message_label_ = nullptr;
        }
        lv_obj_del(container);
        if (lv_obj_get_child_cnt(content_) == 0) {
            ShowEmotion();
        }
        return;
    }
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    HideNovelPageLocked(false);
    if (content_ == nullptr) {
        return;
    }
    lv_obj_clean(content_);
    chat_message_label_ = nullptr;
    ShowEmotion();
    ESP_LOGI(TAG, "Chat messages cleared");
}
#else
void LcdDisplay::SetupUI() {
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();
    DisplayLockGuard lock(this);
    LvglTheme* lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    /* Bottom layer: emoji_box_ - 大尺寸居中表情容器 */
    emoji_box_ = lv_obj_create(screen);
    lv_obj_set_size(emoji_box_, 120, 120);
    lv_obj_set_style_bg_opa(emoji_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(emoji_box_, 0, 0);
    lv_obj_set_style_border_width(emoji_box_, 0, 0);
    lv_obj_set_scrollbar_mode(emoji_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);

    emoji_label_ = lv_label_create(emoji_box_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(emoji_label_, MATERIAL_SYMBOLS_ROBOT_2);
    lv_obj_center(emoji_label_);
    lv_obj_set_style_transform_pivot_x(emoji_label_, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(emoji_label_, LV_PCT(50), 0);
    lv_obj_set_style_transform_scale(emoji_label_, 640, 0);
    lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    emoji_image_ = lv_img_create(emoji_box_);
    lv_obj_set_size(emoji_image_, 112, 112);
    lv_image_set_inner_align(emoji_image_, LV_IMAGE_ALIGN_CENTER);
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_center(emoji_image_);
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    /* Middle layer: preview_image_ - 居中大图（歌曲封面 / 股票卡片自适应尺寸） */
    preview_image_ = lv_image_create(screen);
    lv_obj_set_size(preview_image_, 172, 172);
    lv_image_set_inner_align(preview_image_, LV_IMAGE_ALIGN_CENTER);
    lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, -22);
    lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);

    /* Layer 1: Top bar */
    top_bar_ = lv_obj_create(screen);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 0);

    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    /* Layer 2: Status bar */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.75);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.75);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_width(bottom_bar_, LV_HOR_RES);
    lv_obj_set_height(bottom_bar_, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
#else
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_size(bottom_bar_, LV_HOR_RES, text_font->line_height + lvgl_theme->spacing(8));
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, 0, 0);
    lv_obj_set_style_pad_left(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);

    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
#endif

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);

    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    SetupNovelOverlay(screen);
}

static void SetEmojiBounce(lv_obj_t* emoji_box, bool enable) {
    // 禁用连续 30fps 上下弹跳动画，避免放歌时 LVGL/SPI 高频刷新导致 Core1 崩溃、白屏或底噪
    (void)emoji_box;
    (void)enable;
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (preview_image_ == nullptr) {
        ESP_LOGE(TAG, "Preview image is not initialized");
        return;
    }

    if (image == nullptr) {
        esp_timer_stop(preview_timer_);
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        SetEmojiBounce(emoji_box_, false);
        if (preview_image_cached_) {
            lv_image_set_src(preview_image_, nullptr);
            lv_image_cache_drop(preview_image_cached_->image_dsc());
            preview_image_cached_.reset();
        }
        if (emoji_box_ != nullptr && !novel_page_visible_.load()) {
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
            const char* txt = chat_message_label_ ? lv_label_get_text(chat_message_label_) : "";
            lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, (txt && txt[0] != '\0') ? -82 : 0);
        }
        if (gif_controller_ && !novel_page_visible_.load()) {
            gif_controller_->Start();
        }
        return;
    }

    // 歌曲封面或股票卡片弹出时自动退出小说阅读层，避免叠屏
    HideNovelPageLocked(false);

    auto img_dsc = image->image_dsc();
    lv_image_header_t header = {};
    uint32_t img_w = 0, img_h = 0;
    if (lv_image_decoder_get_info(img_dsc, &header) == LV_RESULT_OK && header.w > 0 && header.h > 0) {
        img_w = header.w;
        img_h = header.h;
    } else {
        // 解码器不认识这张图：清掉上一首残留封面，恢复显示大表情
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        if (preview_image_cached_) {
            lv_image_set_src(preview_image_, nullptr);
            lv_image_cache_drop(preview_image_cached_->image_dsc());
            preview_image_cached_.reset();
        }
        bool is_music = MusicPlayer::GetInstance().IsPlaying();
        bool has_lyrics = is_music && MusicPlayer::GetInstance().HasLyrics();
        bool is_chat_active = (Application::GetInstance().GetDeviceState() != kDeviceStateIdle);
        if (emoji_box_ != nullptr) {
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
            const char* txt = chat_message_label_ ? lv_label_get_text(chat_message_label_) : "";
            int32_t emo_y = (!is_chat_active && is_music)
                                ? (has_lyrics ? -80 : -42)
                                : ((txt && txt[0] != '\0') ? -82 : 0);
            lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, emo_y);
        }
        if (gif_controller_) {
            gif_controller_->Start();
        }
        SetEmojiBounce(emoji_box_, !is_chat_active && is_music && !has_lyrics);
        return;
    }

    if (preview_image_cached_) {
        lv_image_set_src(preview_image_, nullptr);
        lv_image_cache_drop(preview_image_cached_->image_dsc());
        preview_image_cached_.reset();
    }

    preview_image_cached_ = std::move(image);
    img_dsc = preview_image_cached_->image_dsc();

    bool is_music = MusicPlayer::GetInstance().IsPlaying();
    bool has_lyrics = is_music && MusicPlayer::GetInstance().HasLyrics();
    // 竖屏 240x320 股票卡片自动满屏居中展示，且由 StockAssistant 自身的 60 秒定时器管理收起
    bool is_portrait_card = (!is_music && img_h > img_w && img_h >= 240);

    if (is_portrait_card) {
        lv_obj_set_size(preview_image_, width_, height_);
        lv_image_set_inner_align(preview_image_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, 0);
        lv_image_set_src(preview_image_, img_dsc);
        uint32_t scale_w = (static_cast<uint32_t>(width_) * 256) / img_w;
        uint32_t scale_h = (static_cast<uint32_t>(height_) * 256) / img_h;
        uint32_t scale = std::min(scale_w, scale_h);
        if (scale > 512) scale = 512;
        lv_image_set_scale(preview_image_, scale);
    } else {
        uint32_t target_size = has_lyrics ? 104 : 152;
        int32_t y_offset = has_lyrics ? -80 : -42;

        lv_obj_set_size(preview_image_, target_size, target_size);
        lv_image_set_inner_align(preview_image_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, y_offset);
        lv_image_set_src(preview_image_, img_dsc);

        uint32_t max_dim = std::max(img_w, img_h);
        uint32_t scale = (target_size * 256) / max_dim;
        if (scale > 512) scale = 512;
        lv_image_set_scale(preview_image_, scale);
    }

    bool is_chat_active = (Application::GetInstance().GetDeviceState() != kDeviceStateIdle);
    esp_timer_stop(preview_timer_);
    if (is_music && is_chat_active) {
        // 聊天期间仅缓存封面，保持显示表情；聊完恢复播放界面时再显示
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    if (gif_controller_) {
        gif_controller_->Stop();
    }
    if (emoji_box_ != nullptr) {
        lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
    }
    if (is_portrait_card && bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    SetEmojiBounce(emoji_box_, false);
    if (!is_portrait_card && bottom_bar_ != nullptr && !lv_obj_has_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, has_lyrics ? -4 : -8);
    }
    if (!is_music && !is_portrait_card) {
        ESP_ERROR_CHECK(esp_timer_start_once(preview_timer_, PREVIEW_IMAGE_DURATION_MS * 1000));
    }
}

void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    // 屏蔽后台工具调用代码（如 "% self.music.play_song..."、"% search_news..."）上屏
    if (IsHiddenToolCodeMessage(content)) {
        return;
    }
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!",
                 role, content);
    }
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        return;
    }

    bool is_empty = (content == nullptr || content[0] == '\0');
    if (novel_page_visible_.load()) {
        // 小说整页阅读中：屏蔽云端单句字幕覆盖整页；空系统消息也不打断阅读
        if (role != nullptr && strcmp(role, "assistant") == 0) {
            return;
        }
        if (role != nullptr && strcmp(role, "system") == 0 && is_empty) {
            return;
        }
        if (role != nullptr && strcmp(role, "user") == 0 &&
            (is_empty || strcmp(content, "读下一页") == 0)) {
            return;
        }
        // 模式二用户开口说话或出现非空系统警报时，切回正常聊天界面显示
        HideNovelPageLocked(false);
    }

    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, content ? content : "");

    bool is_music_playing = MusicPlayer::GetInstance().IsPlaying();
    bool is_chat_active = (Application::GetInstance().GetDeviceState() != kDeviceStateIdle);
    bool is_music_msg = (!is_empty && strncmp(content, "♪", 3) == 0);

    // 聊天期间暂时隐藏歌曲封面（保留缓存，聊完自动恢复）
    if (is_chat_active && is_music_playing && preview_image_ != nullptr) {
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        if (emotion_uses_image_ && gif_controller_ && !gif_controller_->IsPlaying()) {
            gif_controller_->Start();
        }
    }

    bool has_preview = (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
    bool is_music_ui = !is_chat_active && (is_music_playing || has_preview || is_music_msg);
    bool is_long_text = (!is_empty && strlen(content) > 150);

    if (bottom_bar_ != nullptr) {
        if (is_empty) {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
            SetEmojiBounce(emoji_box_, false);
            if (emoji_box_ != nullptr && !has_preview) {
                lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);
            }
        } else if (!hide_subtitle_) {
            lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
            if (is_long_text && !is_music_ui) {
                if (emoji_box_ != nullptr) lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_style_max_height(bottom_bar_, height_ - 56, 0);
                lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_LEFT, 0);
                lv_obj_align(bottom_bar_, LV_ALIGN_CENTER, 0, 12);
                SetEmojiBounce(emoji_box_, false);
            } else if (is_music_ui) {
                bool has_lyrics = MusicPlayer::GetInstance().HasLyrics();
                if (is_music_msg && preview_image_ != nullptr && preview_image_cached_ != nullptr) {
                    lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, has_lyrics ? -80 : -42);
                    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
                    if (gif_controller_) {
                        gif_controller_->Stop();
                    }
                    if (emoji_box_ != nullptr) {
                        lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
                    }
                    SetEmojiBounce(emoji_box_, false);
                    has_preview = true;
                }
                // 预留空间给：完整歌名 + 最多 2 行歌手（静态省略）+ 3 句歌词；顶部对齐确保绝不裁切歌名
                lv_obj_set_style_max_height(bottom_bar_, has_lyrics ? 178 : 112, 0);
                lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_style_text_line_space(chat_message_label_, 1, 0);
                lv_obj_align(chat_message_label_, LV_ALIGN_TOP_MID, 0, 0);
                lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, has_lyrics ? -4 : -8);
                if (emoji_box_ != nullptr && !has_preview) {
                    lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, has_lyrics ? -80 : -42);
                }
                SetEmojiBounce(emoji_box_, is_music_msg && !has_preview && !has_lyrics);
            } else {
                lv_obj_set_style_text_line_space(chat_message_label_, 0, 0);
                lv_obj_set_style_max_height(bottom_bar_, height_ / 2, 0);
                lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
                lv_obj_align(bottom_bar_, LV_ALIGN_CENTER, 0, 26);
                SetEmojiBounce(emoji_box_, false);
                if (emoji_box_ != nullptr && !has_preview) {
                    lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, -82);
                }
            }
        }
    }
}

void LcdDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    SetEmojiBounce(emoji_box_, false);
    if (chat_message_label_ == nullptr || content == nullptr ||
        strcmp(lv_label_get_text(chat_message_label_), content) != 0) {
        return;
    }
    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, "");
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_box_ != nullptr && !novel_page_visible_.load() &&
        (preview_image_ == nullptr || lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN))) {
        lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);
    }
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    HideNovelPageLocked(false);
    SetEmojiBounce(emoji_box_, false);
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, "");
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_box_ != nullptr &&
        (preview_image_ == nullptr || lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN))) {
        lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);
    }
}
#endif

bool LcdDisplay::SetEmotion(const char* emotion) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetEmotion('%s') called before SetupUI() - emotion will not be displayed!",
                 emotion ? emotion : "");
    }
    if (novel_page_visible_.load()) {
        return true;
    }
    if (emoji_image_ == nullptr || emotion == nullptr) {
        if (setup_ui_called_ && emoji_image_ == nullptr) {
            ESP_LOGW(TAG,
                     "SetEmotion('%s') failed: emoji_image_ is nullptr (SetupUI() was called but "
                     "emoji image not created)",
                     emotion ? emotion : "");
        }
        return false;
    }

    // 固件端聊天表情灵动优化：
    // 1. 倾听态(listening)把默认呆板的 "neutral" 换成 "thinking"（认真听你说话）
    // 2. 聊天态(speaking/listening)若云端总发单一的 "happy"，在友好表情间自然轮换；
    //    云端发了其他明确情绪（如 surprised/sad/angry/embarrassed/cool 等）则原样保留。
    // 3. 待机态(idle)保持安静的 "neutral"，不额外刷屏。
    auto dev_state = Application::GetInstance().GetDeviceState();
    if (dev_state == kDeviceStateListening && strcmp(emotion, "neutral") == 0) {
        emotion = "thinking";
    } else if ((dev_state == kDeviceStateSpeaking || dev_state == kDeviceStateListening) &&
               strcmp(emotion, "happy") == 0) {
        static const char* const kFriendlyEmos[] = {
            "happy", "winking", "relaxed", "laughing", "loving"
        };
        static uint32_t s_happy_idx = 0;
        emotion = kFriendlyEmos[s_happy_idx % (sizeof(kFriendlyEmos) / sizeof(kFriendlyEmos[0]))];
        s_happy_idx++;
    }

    auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
    auto image = emoji_collection != nullptr ? emoji_collection->GetEmojiImage(emotion) : nullptr;
    if (image == nullptr) {
        auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
        const char* utf8 = noto_emoji_get_utf8(emotion);
        const lv_font_t* emotion_font = lvgl_theme->emoji_font()->font();
        if (utf8 == nullptr) {
            utf8 = material_symbols_get_utf8(emotion);
            emotion_font = lvgl_theme->large_icon_font()->font();
        }
        if (utf8 == nullptr || emoji_label_ == nullptr) {
            return false;
        }
        DisplayLockGuard lock(this);
        if (gif_controller_) {
            gif_controller_->Stop();
            if (emoji_image_ != nullptr) {
                lv_image_set_src(emoji_image_, nullptr);
            }
            if (gif_controller_->image_dsc() != nullptr) {
                lv_image_cache_drop(gif_controller_->image_dsc());
            }
            gif_controller_.reset();
        }
        lv_obj_set_style_text_font(emoji_label_, emotion_font, 0);
        lv_label_set_text(emoji_label_, utf8);
        emotion_uses_image_ = false;
        ShowEmotion();
        return true;
    }

    DisplayLockGuard lock(this);
    if (gif_controller_) {
        gif_controller_->Stop();
        if (emoji_image_ != nullptr) {
            lv_image_set_src(emoji_image_, nullptr);
        }
        if (gif_controller_->image_dsc() != nullptr) {
            lv_image_cache_drop(gif_controller_->image_dsc());
        }
        gif_controller_.reset();
    }
    auto apply_emoji_scale = [this](const lv_image_dsc_t* dsc) {
        lv_image_header_t header = {};
        uint32_t w = 0;
        if (dsc) {
            if (lv_image_decoder_get_info(dsc, &header) == LV_RESULT_OK && header.w > 0) {
                w = header.w;
            } else if (dsc->header.w > 0) {
                w = dsc->header.w;
            }
        }
        uint32_t scale = 256;
        if (w > 0 && w < 96) {
            scale = (96 * 256) / w;
            if (scale > 768) scale = 768;
        } else if (w == 0) {
            scale = 640;
        }
        lv_image_set_scale(emoji_image_, scale);
        lv_obj_center(emoji_image_);
    };

    bool shown = false;
    if (image->IsGif()) {
        gif_controller_ = std::make_unique<LvglGif>(image->image_dsc());

        if (gif_controller_->IsLoaded()) {
            gif_controller_->SetFrameCallback(
                [this]() { lv_image_set_src(emoji_image_, gif_controller_->image_dsc()); });

            lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
            apply_emoji_scale(gif_controller_->image_dsc());
            gif_controller_->Start();

            emotion_uses_image_ = true;
            ShowEmotion();
            shown = true;
        } else {
            ESP_LOGE(TAG, "Failed to load GIF for emotion: %s", emotion);
            gif_controller_.reset();
            emotion_uses_image_ = false;
            ShowEmotion();
        }
    } else {
        lv_image_set_src(emoji_image_, image->image_dsc());
        apply_emoji_scale(image->image_dsc());
        emotion_uses_image_ = true;
        ShowEmotion();
        shown = true;
    }

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (strcmp(emotion, "neutral") == 0 && child_count > 0) {
        if (gif_controller_) {
            gif_controller_->Pause();
        }
        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
#endif
    return shown;
}

void LcdDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(theme);
    lv_obj_t* screen = lv_screen_active();

    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    if (text_font->line_height >= 40) {
        lv_obj_set_style_text_font(mute_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(network_label_, large_icon_font, 0);
    } else {
        lv_obj_set_style_text_font(mute_label_, icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, icon_font, 0);
        lv_obj_set_style_text_font(network_label_, icon_font, 0);
    }

    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);

    if (lvgl_theme->background_image() != nullptr) {
        lv_obj_set_style_bg_image_src(container_, lvgl_theme->background_image()->image_dsc(), 0);
    } else {
        lv_obj_set_style_bg_image_src(container_, nullptr, 0);
        lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    }

    if (top_bar_ != nullptr) {
        lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    }

    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);

    if (novel_panel_ != nullptr) {
        constexpr int kFooterScale = 205;
        const int top_offset = text_font->line_height + lvgl_theme->spacing(4) + 2;
        const int panel_h = std::max<int>(80, height_ - top_offset);
        const int footer_h = std::max<int>(22, static_cast<int>((text_font->line_height * kFooterScale) / 256 + 6));
        const int body_h = std::max<int>(40, panel_h - footer_h - 6);

        lv_obj_set_pos(novel_panel_, 0, top_offset);
        lv_obj_set_size(novel_panel_, width_, panel_h);
        lv_obj_set_style_bg_color(novel_panel_, lvgl_theme->background_color(), 0);

        if (novel_body_label_ != nullptr) {
            lv_obj_set_size(novel_body_label_, width_ - 16, body_h);
            lv_obj_align(novel_body_label_, LV_ALIGN_TOP_LEFT, 8, 2);
            lv_obj_set_style_text_color(novel_body_label_, lvgl_theme->text_color(), 0);
        }
        if (novel_divider_ != nullptr) {
            lv_obj_align(novel_divider_, LV_ALIGN_BOTTOM_MID, 0, -footer_h);
            lv_obj_set_style_bg_color(novel_divider_, NovelDividerColor(lvgl_theme), 0);
        }
        if (novel_footer_label_ != nullptr) {
            lv_obj_set_height(novel_footer_label_, text_font->line_height + 2);
            lv_obj_align(novel_footer_label_, LV_ALIGN_BOTTOM_LEFT, 8, -3);
            lv_obj_set_style_text_color(novel_footer_label_, NovelFooterColor(lvgl_theme), 0);
        }
    }

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);

    uint32_t child_count = lv_obj_get_child_cnt(content_);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t* obj = lv_obj_get_child(content_, i);
        if (obj == nullptr) continue;

        lv_obj_t* bubble = nullptr;
        if (lv_obj_get_child_cnt(obj) > 0) {
            lv_opa_t bg_opa = lv_obj_get_style_bg_opa(obj, LV_PART_MAIN);
            bubble = (bg_opa == LV_OPA_TRANSP) ? lv_obj_get_child(obj, 0) : obj;
        } else {
            continue;
        }
        if (bubble == nullptr) continue;

        void* bubble_type_ptr = lv_obj_get_user_data(bubble);
        if (bubble_type_ptr != nullptr) {
            const char* bubble_type = static_cast<const char*>(bubble_type_ptr);
            if (strcmp(bubble_type, "user") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->user_bubble_color(), 0);
            } else if (strcmp(bubble_type, "assistant") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->assistant_bubble_color(), 0);
            } else if (strcmp(bubble_type, "system") == 0 || strcmp(bubble_type, "image") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->system_bubble_color(), 0);
            }
            lv_obj_set_style_border_color(bubble, lvgl_theme->border_color(), 0);
            if (lv_obj_get_child_cnt(bubble) > 0) {
                lv_obj_t* text = lv_obj_get_child(bubble, 0);
                if (text != nullptr) {
                    lv_obj_set_style_text_color(
                        text,
                        (strcmp(bubble_type, "system") == 0) ? lvgl_theme->system_text_color()
                                                             : lvgl_theme->text_color(),
                        0);
                }
            }
        } else {
            ESP_LOGW(TAG, "child[%lu] Bubble type is not found", i);
        }
    }
#else
    if (chat_message_label_ != nullptr) {
        lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    }
#endif

    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    Display::SetTheme(lvgl_theme);
}

void LcdDisplay::SetHideSubtitle(bool hide) {
    DisplayLockGuard lock(this);
    hide_subtitle_ = hide;

    if (bottom_bar_ != nullptr && !novel_page_visible_.load()) {
        if (hide) {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        } else {
            const char* text =
                (chat_message_label_ != nullptr) ? lv_label_get_text(chat_message_label_) : nullptr;
            if (text != nullptr && text[0] != '\0') {
                lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}
