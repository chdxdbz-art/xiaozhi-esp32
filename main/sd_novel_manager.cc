#include "sd_novel_manager.h"
#include "music_player.h"
#include "stock_assistant.h"
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <driver/spi_common.h>
#include <driver/gpio.h>
#include <dirent.h>
#include <sys/stat.h>
#include <algorithm>
#include <cJSON.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cctype>

static const char* TAG = "SdNovel";
static const char* MOUNT_POINT = "/sdcard";

// 引脚分配：避开麦克风(4/5/6)、功放(7/15/16)、2.4寸彩屏(21/40/41/42/45/47)、灯(18)
#define SD_PIN_CS   GPIO_NUM_11
#define SD_PIN_MOSI GPIO_NUM_12
#define SD_PIN_SCK  GPIO_NUM_13
#define SD_PIN_MISO GPIO_NUM_14

static const char* UPLOAD_HTML = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>小智本地管理</title>
  <style>
    body{font-family:sans-serif;max-width:520px;margin:20px auto;padding:0 14px;background:#f5f6f8;color:#222}
    .card{background:#fff;border-radius:10px;padding:16px;margin-bottom:16px;box-shadow:0 2px 8px rgba(0,0,0,.06)}
    h3{margin:0 0 10px;font-size:16px}
    p{margin:6px 0;font-size:13px;color:#666}
    button{background:#1976d2;color:#fff;border:none;border-radius:6px;padding:8px 16px;cursor:pointer;font-size:14px;margin-right:6px}
    button:active{opacity:.85}
    .sec{background:#455a64}
    .del{background:#e53935;padding:4px 10px;font-size:13px;margin-left:8px;margin-right:0}
    .row{display:flex;justify-content:space-between;align-items:center;padding:7px 0;border-bottom:1px solid #eee}
    input[type=text]{width:100%;box-sizing:border-box;margin:8px 0;padding:8px;border:1px solid #ddd;border-radius:6px;font-size:14px}
    label.chk{display:flex;align-items:center;gap:6px;font-size:13px;color:#333;margin:10px 0 6px}
  </style>
</head>
<body>
  <div class="card">
    <h3>1. 批量上传小说 (.txt) / 歌曲 (.mp3) 到 SD 卡</h3>
    <p>支持一次多选多个文件排队上传；<b>.txt 小说会自动识别 GBK/UTF-16 并转为 UTF-8</b>（免手动另存，上传期间请勿刷新）：</p>
    <input type="file" id="file" accept=".txt,.mp3" multiple style="margin:8px 0;width:100%">
    <button id="up_btn" onclick="uploadFile()">开始上传</button>
    <div id="up_bar_wrap" style="display:none;background:#e0e0e0;border-radius:4px;height:8px;overflow:hidden;margin:10px 0 4px">
      <div id="up_bar" style="background:#1976d2;height:100%;width:0%;transition:width .15s"></div>
    </div>
    <p id="up_status"></p>
  </div>

  <div class="card">
    <h3>2. 自定义在线音乐源（按顺序接力搜索）</h3>
    <p>每行填一个接口模板（用 <code>%s</code> 代表歌名，留空保存可恢复默认）：</p>
    <textarea id="api" rows="4" style="width:100%;box-sizing:border-box;margin:8px 0;padding:8px;border:1px solid #ddd;border-radius:6px"
      placeholder="留空保存即自动使用默认顺序：&#10;1. 电脑端 http://192.168.1.3:5000/music?word=%s&choose=1&#10;2. 网易云（官方公开源 + vkeys）&#10;3. 酷我聚合源"></textarea>
    <button onclick="saveApi()">保存音乐源</button>
    <p id="api_status"></p>
  </div>

  <div class="card">
    <h3>3. 股票量化副屏（电脑端地址）</h3>
    <p>填 <code>finance_server1.py</code> 地址（留空保存恢复默认 <code>http://192.168.1.3:8080</code>）：</p>
    <input type="text" id="stock_url" placeholder="http://192.168.1.3:8080">
    <button onclick="saveStockUrl()">保存地址</button>
    <button class="sec" onclick="testStock()">测试连通</button>
    <label class="chk"><input type="checkbox" id="stock_mute" onchange="saveStockMute()"> 静音测试预警（TEST 级别不弹窗播报）</label>
    <p id="stock_status"></p>
  </div>

  <div class="card">
    <h3>4. SD 卡文件管理</h3>
    <button onclick="loadFiles()" style="margin-bottom:10px">刷新列表</button>
    <div id="flist" style="font-size:14px;color:#333">加载中...</div>
  </div>

<script>
function uploadSingleFile(blob, filename, onProgress) {
  return new Promise((resolve) => {
    const xhr = new XMLHttpRequest();
    xhr.open('POST', '/upload?name=' + encodeURIComponent(filename), true);
    xhr.upload.onprogress = (e) => {
      if (e.lengthComputable && e.total > 0) {
        onProgress(e.loaded / e.total);
      }
    };
    xhr.onload = () => resolve(xhr.status >= 200 && xhr.status < 300);
    xhr.onerror = () => resolve(false);
    xhr.ontimeout = () => resolve(false);
    xhr.send(blob);
  });
}

async function ensureUtf8Txt(file) {
  if (!file.name.toLowerCase().endsWith('.txt')) {
    return { blob: file, converted: '' };
  }
  const buf = await file.arrayBuffer();
  const bytes = new Uint8Array(buf);
  if (bytes.length === 0) return { blob: file, converted: '' };

  // 1. UTF-8 BOM: 去掉 BOM 头后直接作为纯 UTF-8 上传
  if (bytes.length >= 3 && bytes[0] === 0xEF && bytes[1] === 0xBB && bytes[2] === 0xBF) {
    return { blob: new Blob([bytes.subarray(3)], { type: 'text/plain;charset=utf-8' }), converted: 'UTF-8去BOM' };
  }
  // 2. UTF-16LE / UTF-16BE BOM
  if (bytes.length >= 2 && bytes[0] === 0xFF && bytes[1] === 0xFE) {
    const text = new TextDecoder('utf-16le').decode(bytes.subarray(2));
    return { blob: new Blob([text], { type: 'text/plain;charset=utf-8' }), converted: 'UTF-16→UTF-8' };
  }
  if (bytes.length >= 2 && bytes[0] === 0xFE && bytes[1] === 0xFF) {
    const text = new TextDecoder('utf-16be').decode(bytes.subarray(2));
    return { blob: new Blob([text], { type: 'text/plain;charset=utf-8' }), converted: 'UTF-16→UTF-8' };
  }
  // 3. 严格检测是否已是合法 UTF-8
  try {
    new TextDecoder('utf-8', { fatal: true }).decode(bytes);
    return { blob: file, converted: '' };
  } catch (e) {}

  // 4. 非 UTF-8（国内小说站最常见的 GBK / GB18030 / ANSI）：自动转成 UTF-8
  let text = '';
  try {
    text = new TextDecoder('gb18030').decode(bytes);
  } catch (e) {
    text = new TextDecoder('gbk').decode(bytes);
  }
  return { blob: new Blob([text], { type: 'text/plain;charset=utf-8' }), converted: 'GBK→UTF-8' };
}

async function uploadFile() {
  const input = document.getElementById('file');
  const files = Array.from(input.files || []);
  const st = document.getElementById('up_status');
  const btn = document.getElementById('up_btn');
  const wrap = document.getElementById('up_bar_wrap');
  const bar = document.getElementById('up_bar');
  if (!files.length) { st.textContent = '请先选择至少一个文件'; return; }

  btn.disabled = true;
  btn.style.opacity = '.6';
  wrap.style.display = 'block';
  bar.style.width = '0%';

  let okCount = 0;
  let convCount = 0;
  const failed = [];
  const total = files.length;

  for (let i = 0; i < total; i++) {
    const f = files[i];
    let payload = f;
    let tag = '';
    if (f.name.toLowerCase().endsWith('.txt')) {
      st.textContent = `正在检测编码 (${i + 1}/${total})：${f.name} ...`;
      try {
        const res = await ensureUtf8Txt(f);
        payload = res.blob;
        if (res.converted) {
          convCount++;
          tag = ` [${res.converted}]`;
        }
      } catch (e) {}
    }
    st.textContent = `正在上传 (${i + 1}/${total})：${f.name}${tag} ... 0%`;
    const ok = await uploadSingleFile(payload, f.name, (ratio) => {
      const filePct = Math.min(100, Math.round(ratio * 100));
      const totalPct = Math.min(100, Math.round(((i + ratio) / total) * 100));
      bar.style.width = totalPct + '%';
      st.textContent = `正在上传 (${i + 1}/${total})：${f.name}${tag} ... ${filePct}%`;
    });
    if (ok) {
      okCount++;
    } else {
      failed.push(f.name);
    }
    bar.style.width = Math.round(((i + 1) / total) * 100) + '%';
  }

  btn.disabled = false;
  btn.style.opacity = '1';
  const convTip = convCount > 0 ? `（含自动转码 ${convCount} 本）` : '';
  if (failed.length === 0) {
    st.textContent = `全部上传完成：共 ${okCount} 个文件${convTip}`;
    input.value = '';
  } else {
    st.textContent = `上传结束：成功 ${okCount} 个${convTip}，失败 ${failed.length} 个（${failed.join('、')}）`;
  }
  if (okCount > 0) loadFiles();
}

async function loadApi() {
  try {
    const res = await fetch('/api/music_api');
    if (res.ok) document.getElementById('api').value = await res.text();
  } catch (e) {}
}

async function saveApi() {
  const st = document.getElementById('api_status');
  const val = document.getElementById('api').value;
  st.textContent = '保存中...';
  try {
    const res = await fetch('/api/music_api', { method: 'POST', body: val });
    st.textContent = res.ok ? '已保存并立即生效！' : '保存失败';
  } catch (e) { st.textContent = '请求失败'; }
}

async function loadStock() {
  try {
    const res = await fetch('/api/stock_status');
    if (!res.ok) return;
    const d = await res.json();
    document.getElementById('stock_url').value = d.server_url || '';
    document.getElementById('stock_mute').checked = !!d.mute_test;
    const st = document.getElementById('stock_status');
    st.textContent = d.online ? ('状态：在线 ✓' + (d.last_alert ? (' | 最近预警：' + d.last_alert) : ''))
                              : '状态：电脑行情端未连接（可先保存地址，电脑启动后再测）';
  } catch (e) {}
}

async function saveStockUrl() {
  const st = document.getElementById('stock_status');
  const val = document.getElementById('stock_url').value.trim();
  st.textContent = '保存中...';
  try {
    const res = await fetch('/api/stock_url', { method: 'POST', body: val });
    st.textContent = res.ok ? '地址已保存并立即生效！' : '保存失败';
    if (res.ok) loadStock();
  } catch (e) { st.textContent = '请求失败'; }
}

async function testStock() {
  document.getElementById('stock_status').textContent = '正在探活...';
  await loadStock();
}

async function saveStockMute() {
  const checked = document.getElementById('stock_mute').checked;
  try {
    await fetch('/api/stock_mute', { method: 'POST', body: checked ? '1' : '0' });
    loadStock();
  } catch (e) {}
}

async function loadFiles() {
  const el = document.getElementById('flist');
  el.textContent = '加载中...';
  try {
    const res = await fetch('/api/files');
    const files = await res.json();
    if (!files.length) { el.textContent = 'SD 卡为空（或未插卡）'; return; }
    el.innerHTML = files.map(f =>
      `<div class="row"><span style="word-break:break-all">${f}</span>` +
      `<button class="del" onclick="delFile('${encodeURIComponent(f)}')">删除</button></div>`
    ).join('');
  } catch (e) { el.textContent = '读取失败'; }
}

async function delFile(encodedName) {
  const name = decodeURIComponent(encodedName);
  if (!confirm('确定要删除 ' + name + ' 吗？')) return;
  const res = await fetch('/api/delete', { method: 'POST', body: name });
  if (res.ok) loadFiles(); else alert('删除失败');
}

window.addEventListener('load', () => { loadApi(); loadStock(); loadFiles(); });
</script>
</body>
</html>
)rawliteral";

static std::string UrlDecode(const char* src) {
    std::string out;
    while (*src) {
        if (*src == '%' && src[1] && src[2]) {
            char hex[3] = {src[1], src[2], '\0'};
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            src += 3;
        } else if (*src == '+') {
            out.push_back(' ');
            src++;
        } else {
            out.push_back(*src++);
        }
    }
    return out;
}

static std::string ReadReqBody(httpd_req_t* req, size_t max_len) {
    size_t len = std::min<size_t>(req->content_len > 0 ? static_cast<size_t>(req->content_len) : 0, max_len);
    std::string body(len, '\0');
    size_t total = 0;
    while (total < len) {
        int recv_len = httpd_req_recv(req, &body[total], len - total);
        if (recv_len <= 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) continue;
            return "";
        }
        total += static_cast<size_t>(recv_len);
    }
    body.resize(total);
    return body;
}

bool SdNovelManager::InitSdCard() {
    if (sd_mounted_) return true;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    // 彩屏占用的是 SPI3_HOST，SD 卡必须使用空闲的 SPI2_HOST
    host.slot = SPI2_HOST;
    host.max_freq_khz = 4000;

    static bool spi2_bus_inited = false;
    if (!spi2_bus_inited) {
        spi_bus_config_t bus_cfg = {};
        bus_cfg.mosi_io_num = SD_PIN_MOSI;
        bus_cfg.miso_io_num = SD_PIN_MISO;
        bus_cfg.sclk_io_num = SD_PIN_SCK;
        bus_cfg.quadwp_io_num = -1;
        bus_cfg.quadhd_io_num = -1;
        bus_cfg.max_transfer_sz = 4096;

        esp_err_t init_ret = spi_bus_initialize((spi_host_device_t)host.slot, &bus_cfg, SPI_DMA_CH_AUTO);
        if (init_ret != ESP_OK && init_ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "SPI2 bus init failed: %s", esp_err_to_name(init_ret));
            return false;
        }
        // 必须在 spi_bus_initialize 之后开启内部上拉，否则会被驱动重置（裸 3.3V 卡槽无外置上拉电阻）
        gpio_set_pull_mode(SD_PIN_MISO, GPIO_PULLUP_ONLY);
        gpio_set_pull_mode(SD_PIN_MOSI, GPIO_PULLUP_ONLY);
        gpio_set_pull_mode(SD_PIN_SCK, GPIO_PULLUP_ONLY);
        spi2_bus_inited = true;
    }

    ESP_LOGI(TAG, "Mounting SD on SPI2 (CS=%d MOSI=%d SCK=%d MISO=%d), MISO idle=%d",
             SD_PIN_CS, SD_PIN_MOSI, SD_PIN_SCK, SD_PIN_MISO, gpio_get_level(SD_PIN_MISO));

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = SD_PIN_CS;
    slot_config.host_id = (spi_host_device_t)host.slot;

    sdmmc_card_t* card = nullptr;
    esp_err_t ret = esp_vfs_fat_sdspi_mount(MOUNT_POINT, &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SD card not mounted (maybe not inserted): %s", esp_err_to_name(ret));
        return false;
    }

    sd_mounted_ = true;
    ESP_LOGI(TAG, "SD card mounted successfully at %s", MOUNT_POINT);
    return true;
}

static esp_err_t index_get_handler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, UPLOAD_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t upload_post_handler(httpd_req_t* req) {
    if (!SdNovelManager::GetInstance().InitSdCard()) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char query[384] = {0};
    char raw_name[320] = "novel.txt";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "name", raw_name, sizeof(raw_name));
    }

    std::string decoded_name = UrlDecode(raw_name);
    if (decoded_name.empty()) decoded_name = "novel.txt";
    std::string filepath = std::string(MOUNT_POINT) + "/" + decoded_name;

    FILE* fp = fopen(filepath.c_str(), "wb");
    if (!fp) {
        ESP_LOGE(TAG, "Failed to open file for writing: %s", filepath.c_str());
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    std::vector<char> buf(4096);
    int remaining = req->content_len;
    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf.data(), std::min(remaining, (int)buf.size()));
        if (recv_len <= 0) {
            if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) continue;
            fclose(fp);
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        fwrite(buf.data(), 1, recv_len, fp);
        remaining -= recv_len;
    }
    fclose(fp);
    // 重新上传同名小说时清除旧书签，避免偏移量错位
    std::string pos_path = filepath + ".pos";
    remove(pos_path.c_str());
    ESP_LOGI(TAG, "Uploaded file: %s", filepath.c_str());
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t music_api_get_handler(httpd_req_t* req) {
    std::string url = MusicPlayer::GetInstance().GetApiUrl();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, url.c_str());
    return ESP_OK;
}

static esp_err_t music_api_post_handler(httpd_req_t* req) {
    std::string url = ReadReqBody(req, 1024);
    while (!url.empty() && (url.back() == '\r' || url.back() == '\n' || url.back() == ' ')) {
        url.pop_back();
    }
    MusicPlayer::GetInstance().SetApiUrl(url);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t stock_alert_post_handler(httpd_req_t* req) {
    std::string body = ReadReqBody(req, 2048);
    if (body.empty()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    std::string reply;
    bool ok = StockAssistant::GetInstance().HandlePushAlertJson(body, reply);
    (void)ok;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, reply.c_str());
    return ESP_OK;
}

static esp_err_t stock_url_get_handler(httpd_req_t* req) {
    std::string url = StockAssistant::GetInstance().GetServerUrl();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, url.c_str());
    return ESP_OK;
}

static esp_err_t stock_url_post_handler(httpd_req_t* req) {
    std::string url = ReadReqBody(req, 256);
    StockAssistant::GetInstance().SetServerUrl(url);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t stock_status_get_handler(httpd_req_t* req) {
    std::string status_json = StockAssistant::GetInstance().GetStatusJson();
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, status_json.c_str());
    return ESP_OK;
}

static esp_err_t stock_mute_get_handler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, StockAssistant::GetInstance().IsTestMuted() ? "1" : "0");
    return ESP_OK;
}

static esp_err_t stock_mute_post_handler(httpd_req_t* req) {
    std::string val = ReadReqBody(req, 16);
    bool muted = (!val.empty() && (val[0] == '1' || val[0] == 't' || val[0] == 'T'));
    StockAssistant::GetInstance().SetTestMuted(muted);
    httpd_resp_sendstr(req, muted ? "1" : "0");
    return ESP_OK;
}

static esp_err_t files_get_handler(httpd_req_t* req) {
    cJSON* arr = cJSON_CreateArray();
    if (SdNovelManager::GetInstance().InitSdCard()) {
        DIR* dir = opendir("/sdcard");
        if (dir) {
            struct dirent* entry;
            while ((entry = readdir(dir)) != nullptr) {
                std::string name = entry->d_name;
                if (name == "." || name == "..") continue;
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
