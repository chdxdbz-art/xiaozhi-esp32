nue;
                cJSON_AddItemToArray(arr, cJSON_CreateString(name.c_str()));
            }
            closedir(dir);
        }
    }
    char* str = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, str ? str : "[]");
    if (str) free(str);
    return ESP_OK;
}

static esp_err_t delete_post_handler(httpd_req_t* req) {
    if (!SdNovelManager::GetInstance().InitSdCard()) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    std::string name = ReadReqBody(req, 255);
    if (name.empty() || name.find('/') != std::string::npos || name.find("..") != std::string::npos) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
        return ESP_FAIL;
    }
    std::string full_path = "/sdcard/" + name;
    if (remove(full_path.c_str()) == 0) {
        httpd_resp_sendstr(req, "OK");
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Delete failed");
    return ESP_FAIL;
}

bool SdNovelManager::StartWebServer() {
    if (server_ != nullptr) return true;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.stack_size = 8192;
    // 默认仅支持 8 个路由，新增股票推送与管理接口后必须扩容
    config.max_uri_handlers = 16;

    if (httpd_start(&server_, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start web server");
        return false;
    }

    httpd_uri_t index_uri = { .uri = "/", .method = HTTP_GET, .handler = index_get_handler, .user_ctx = nullptr };
    httpd_uri_t upload_uri = { .uri = "/upload", .method = HTTP_POST, .handler = upload_post_handler, .user_ctx = nullptr };
    httpd_register_uri_handler(server_, &index_uri);
    httpd_register_uri_handler(server_, &upload_uri);

    httpd_uri_t music_api_get = { .uri = "/api/music_api", .method = HTTP_GET, .handler = music_api_get_handler, .user_ctx = nullptr };
    httpd_uri_t music_api_post = { .uri = "/api/music_api", .method = HTTP_POST, .handler = music_api_post_handler, .user_ctx = nullptr };
    httpd_register_uri_handler(server_, &music_api_get);
    httpd_register_uri_handler(server_, &music_api_post);

    httpd_uri_t stock_alert_post = { .uri = "/api/stock_alert", .method = HTTP_POST, .handler = stock_alert_post_handler, .user_ctx = nullptr };
    httpd_uri_t stock_url_get = { .uri = "/api/stock_url", .method = HTTP_GET, .handler = stock_url_get_handler, .user_ctx = nullptr };
    httpd_uri_t stock_url_post = { .uri = "/api/stock_url", .method = HTTP_POST, .handler = stock_url_post_handler, .user_ctx = nullptr };
    httpd_uri_t stock_status_get = { .uri = "/api/stock_status", .method = HTTP_GET, .handler = stock_status_get_handler, .user_ctx = nullptr };
    httpd_uri_t stock_mute_get = { .uri = "/api/stock_mute", .method = HTTP_GET, .handler = stock_mute_get_handler, .user_ctx = nullptr };
    httpd_uri_t stock_mute_post = { .uri = "/api/stock_mute", .method = HTTP_POST, .handler = stock_mute_post_handler, .user_ctx = nullptr };
    httpd_register_uri_handler(server_, &stock_alert_post);
    httpd_register_uri_handler(server_, &stock_url_get);
    httpd_register_uri_handler(server_, &stock_url_post);
    httpd_register_uri_handler(server_, &stock_status_get);
    httpd_register_uri_handler(server_, &stock_mute_get);
    httpd_register_uri_handler(server_, &stock_mute_post);

    httpd_uri_t files_uri = { .uri = "/api/files", .method = HTTP_GET, .handler = files_get_handler, .user_ctx = nullptr };
    httpd_uri_t delete_uri = { .uri = "/api/delete", .method = HTTP_POST, .handler = delete_post_handler, .user_ctx = nullptr };
    httpd_register_uri_handler(server_, &files_uri);
    httpd_register_uri_handler(server_, &delete_uri);

    ESP_LOGI(TAG, "Novel/Music/Stock web server started on port 80");
    return true;
}

std::string SdNovelManager::ListNovels() {
    if (!sd_mounted_ && !InitSdCard()) return "未检测到 SD 卡，请检查接线或插卡。";
    DIR* dir = opendir(MOUNT_POINT);
    if (!dir) return "无法打开 SD 卡目录。";

    std::string list;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (name.size() > 4) {
            std::string ext = name.substr(name.size() - 4);
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".txt") {
                if (!list.empty()) list += "、";
                list += name;
            }
        }
    }
    closedir(dir);
    return list.empty() ? "SD 卡里还没有 txt 小说，请用浏览器打开设备 IP 上传。" : ("SD 卡里的小说有：" + list);
}

long SdNovelManager::LoadBookmark(const std::string& filename) {
    std::string pos_path = std::string(MOUNT_POINT) + "/" + filename + ".pos";
    FILE* fp = fopen(pos_path.c_str(), "r");
    if (!fp) return 0;
    long offset = 0;
    fscanf(fp, "%ld", &offset);
    fclose(fp);
    return offset;
}

void SdNovelManager::SaveBookmark(const std::string& filename, long offset) {
    std::string pos_path = std::string(MOUNT_POINT) + "/" + filename + ".pos";
    FILE* fp = fopen(pos_path.c_str(), "w");
    if (fp) {
        fprintf(fp, "%ld", offset);
        fclose(fp);
    }
}

static bool IsLikelyValidUtf8(const char* data, size_t len) {
    size_t i = 0;
    size_t bad = 0;
    while (i < len) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c < 0x80) {
            i++;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len &&
                   (static_cast<unsigned char>(data[i + 1]) & 0xC0) == 0x80) {
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
                   (static_cast<unsigned char>(data[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(data[i + 2]) & 0xC0) == 0x80) {
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len &&
                   (static_cast<unsigned char>(data[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(data[i + 2]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(data[i + 3]) & 0xC0) == 0x80) {
            i += 4;
        } else {
            bad++;
            i++;
        }
    }
    return bad <= 3;
}

std::string SdNovelManager::ReadNextPage(const std::string& filename) {
    if (!sd_mounted_ && !InitSdCard()) return "未检测到 SD 卡。";

    std::string filepath = std::string(MOUNT_POINT) + "/" + filename;
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return "找不到小说文件：" + filename;

    long offset = LoadBookmark(filename);
    fseek(fp, offset, SEEK_SET);

    // 使用堆内存每次读取约 900 字节（约 300 汉字，约 50~60 秒翻一页，且避免占满栈帧）
    constexpr size_t kPageBytes = 900;
    std::string buf(kPageBytes, '\0');
    size_t read_len = fread(buf.data(), 1, kPageBytes, fp);
    fclose(fp);

    if (read_len == 0) {
        auto_reading_ = false;
        pending_next_page_ = false;
        return "这本小说已经全部读完了。";
    }

    size_t start_pos = 0;
    if (offset == 0 && read_len >= 3 &&
        static_cast<unsigned char>(buf[0]) == 0xEF &&
        static_cast<unsigned char>(buf[1]) == 0xBB &&
        static_cast<unsigned char>(buf[2]) == 0xBF) {
        start_pos = 3;
    }

    // 读满一页时：先保证不切断多字节 UTF-8 汉字，再尽量在句号/感叹号/问号/换行处自然断句
    size_t valid_len = read_len;
    if (read_len == kPageBytes) {
        while (valid_len > start_pos &&
               (static_cast<unsigned char>(buf[valid_len - 1]) & 0xC0) == 0x80) {
            valid_len--;
        }
        if (valid_len > start_pos &&
            (static_cast<unsigned char>(buf[valid_len - 1]) & 0x80) != 0) {
            valid_len--;
        }
        if (valid_len <= start_pos) valid_len = read_len;

        size_t min_cut = start_pos + (valid_len - start_pos) / 2;
        size_t best_cut = valid_len;
        for (size_t pos = valid_len; pos > min_cut; --pos) {
            if (buf[pos - 1] == '\n') {
                best_cut = pos;
                break;
            }
            if (pos >= start_pos + 3) {
                unsigned char b0 = static_cast<unsigned char>(buf[pos - 3]);
                unsigned char b1 = static_cast<unsigned char>(buf[pos - 2]);
                unsigned char b2 = static_cast<unsigned char>(buf[pos - 1]);
                // 匹配中文句号(。)、感叹号(！)、问号(？)、分号(；)、右双引号(”)
                bool is_end_punct =
                    (b0 == 0xE3 && b1 == 0x80 && b2 == 0x82) ||
                    (b0 == 0xEF && b1 == 0xBC && (b2 == 0x81 || b2 == 0x9F || b2 == 0x9B)) ||
                    (b0 == 0xE2 && b1 == 0x80 && b2 == 0x9D);
                if (is_end_punct) {
                    best_cut = pos;
                    break;
                }
            }
        }
        valid_len = best_cut;
    }

    if (!IsLikelyValidUtf8(buf.data() + start_pos, valid_len - start_pos)) {
        auto_reading_ = false;
        pending_next_page_ = false;
        return "这本小说不是 UTF-8 编码，请通过小智网页重新上传一次，网页会自动帮您转码。";
    }

    SaveBookmark(filename, offset + static_cast<long>(valid_len));
    return buf.substr(start_pos, valid_len - start_pos);
}

void SdNovelManager::SetAutoRead(bool enable, const std::string& filename) {
    auto_reading_ = enable;
    if (!enable) pending_next_page_ = false;
    if (!filename.empty()) current_book_ = filename;
}
