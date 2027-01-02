#include "sd_novel_manager.h"
#include "music_player.h"
#include "stock_assistant.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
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
    std::string chap_path = filepath + ".chap";
    remove(chap_path.c_str());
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
        remove((full_path + ".pos").c_str());
        remove((full_path + ".chap").c_str());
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

namespace {

std::string ToLowerAsciiNovel(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string TrimWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[start]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            start++;
        } else if (start + 2 < s.size() && c == 0xE3 &&
                   static_cast<unsigned char>(s[start + 1]) == 0x80 &&
                   static_cast<unsigned char>(s[start + 2]) == 0x80) {
            // 全角空格 U+3000
            start += 3;
        } else {
            break;
        }
    }
    size_t end = s.size();
    while (end > start) {
        unsigned char c = static_cast<unsigned char>(s[end - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            end--;
        } else if (end >= start + 3 &&
                   static_cast<unsigned char>(s[end - 3]) == 0xE3 &&
                   static_cast<unsigned char>(s[end - 2]) == 0x80 &&
                   static_cast<unsigned char>(s[end - 1]) == 0x80) {
            end -= 3;
        } else {
            break;
        }
    }
    return s.substr(start, end - start);
}

bool EndsWithTxt(const std::string& name) {
    if (name.size() <= 4) return false;
    return ToLowerAsciiNovel(name.substr(name.size() - 4)) == ".txt";
}

size_t Utf8CharLen(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

bool IsLikelyValidUtf8(const char* data, size_t len) {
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

bool IsChapterHeadingLine(const std::string& raw_line) {
    std::string line = TrimWhitespace(raw_line);
    if (line.empty() || line.size() > 96) return false;

    // 匹配 "第...章/回/节/集/卷/幕/篇/话"
    if (line.rfind("第", 0) == 0) {
        static const char* const kUnits[] = {"章", "回", "节", "集", "卷", "幕", "篇", "话"};
        for (const char* u : kUnits) {
            size_t p = line.find(u, 3);
            if (p != std::string::npos && p <= 36) {
                return true;
            }
        }
    }
    static const char* const kSpecials[] = {"序章", "序幕", "楔子", "引子", "前言", "尾声", "番外", "后记"};
    for (const char* sp : kSpecials) {
        if (line.rfind(sp, 0) == 0) return true;
    }
    std::string low = ToLowerAsciiNovel(line);
    if (low.rfind("chapter", 0) == 0) return true;
    return false;
}

std::string CleanBookTitle(const std::string& filename) {
    std::string title = filename;
    if (EndsWithTxt(title)) {
        title.resize(title.size() - 4);
    }
    return title;
}

std::string TruncateUtf8Chars(const std::string& s, size_t max_chars, bool& truncated) {
    truncated = false;
    size_t count = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t clen = Utf8CharLen(static_cast<unsigned char>(s[i]));
        if (i + clen > s.size()) break;
        if (count >= max_chars) {
            truncated = true;
            break;
        }
        count++;
        i += clen;
    }
    return s.substr(0, i);
}

std::string BuildFooterText(const std::string& filename, const std::string& chapter) {
    std::string title = CleanBookTitle(filename);
    // 含书名号《》在内最多显示 8 个字符：书名 <= 6 字完整显示，超过 6 字取前 5 字 + “…”
    bool over_limit = false;
    TruncateUtf8Chars(title, 6, over_limit);
    std::string short_title;
    if (over_limit) {
        bool dummy = false;
        short_title = "《" + TruncateUtf8Chars(title, 5, dummy) + "…》";
    } else {
        short_title = "《" + title + "》";
    }
    if (chapter.empty()) {
        return short_title;
    }
    return short_title + "·" + chapter;
}

// 阿拉伯数字(1~9999)转简体中文数字（如 25 -> "二十五", 105 -> "一百零五", 12 -> "十二"）
std::string IntToChineseNum(int num) {
    if (num <= 0 || num > 9999) return "";
    static const char* const kDigits[] = {"零", "一", "二", "三", "四", "五", "六", "七", "八", "九"};
    std::string out;
    int qian = num / 1000;
    int bai = (num % 1000) / 100;
    int shi = (num % 100) / 10;
    int ge = num % 10;
    bool need_zero = false;

    if (qian > 0) {
        out += kDigits[qian];
        out += "千";
    }
    if (bai > 0) {
        out += kDigits[bai];
        out += "百";
    } else if (qian > 0 && (shi > 0 || ge > 0)) {
        need_zero = true;
    }
    if (shi > 0) {
        if (need_zero) {
            out += "零";
            need_zero = false;
        }
        if (!(shi == 1 && qian == 0 && bai == 0)) {
            out += kDigits[shi];
        }
        out += "十";
    } else if (bai > 0 && ge > 0) {
        need_zero = true;
    }
    if (ge > 0) {
        if (need_zero) out += "零";
        out += kDigits[ge];
    }
    return out;
}

// 从查询词中提取章节序号（支持阿拉伯数字与中文数字，如 "25" / "第25章" / "第二十五回" / "一百零八"）
int ExtractChapterNumber(const std::string& query) {
    // 1. 优先提取阿拉伯数字
    for (size_t i = 0; i < query.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(query[i]))) {
            int val = 0;
            while (i < query.size() && std::isdigit(static_cast<unsigned char>(query[i]))) {
                val = val * 10 + (query[i] - '0');
                i++;
                if (val > 99999) break;
            }
            if (val > 0) return val;
        }
    }

    // 2. 解析中文数字（零一二两三四五六七八九十百千）
    auto match_cn = [](const std::string& s, size_t pos, int& digit, int& unit, size_t& len) -> bool {
        struct MapItem { const char* str; int d; int u; };
        static const MapItem kMap[] = {
            {"零", 0, 0}, {"〇", 0, 0},
            {"一", 1, 0}, {"二", 2, 0}, {"两", 2, 0}, {"三", 3, 0}, {"四", 4, 0},
            {"五", 5, 0}, {"六", 6, 0}, {"七", 7, 0}, {"八", 8, 0}, {"九", 9, 0},
            {"十", -1, 10}, {"百", -1, 100}, {"千", -1, 1000},
        };
        for (const auto& m : kMap) {
            size_t ml = std::strlen(m.str);
            if (pos + ml <= s.size() && s.compare(pos, ml, m.str) == 0) {
                digit = m.d;
                unit = m.u;
                len = ml;
                return true;
            }
        }
        return false;
    };

    for (size_t i = 0; i < query.size(); ) {
        int d = 0, u = 0;
        size_t len = 0;
        if (match_cn(query, i, d, u, len)) {
            int total = 0;
            int cur = 0;
            bool saw_any = false;
            while (i < query.size() && match_cn(query, i, d, u, len)) {
                saw_any = true;
                if (u > 0) {
                    if (cur == 0) cur = 1;
                    total += cur * u;
                    cur = 0;
                } else {
                    cur = d;
                }
                i += len;
            }
            total += cur;
            if (saw_any && total > 0) return total;
        } else {
            i += Utf8CharLen(static_cast<unsigned char>(query[i]));
        }
    }
    return 0;
}

bool LineMatchesChapterNumber(const std::string& trimmed, int num,
                              const std::string& arabic_str,
                              const std::string& cn_str) {
    if (trimmed.empty() || trimmed.size() > 96 || num <= 0) return false;

    static const char* const kUnits[] = {"章", "回", "节", "集", "卷", "幕", "篇", "话"};
    auto check_prefix_di = [&](const std::string& num_tok) -> bool {
        if (num_tok.empty()) return false;
        std::string head = "第" + num_tok;
        if (trimmed.rfind(head, 0) != 0) return false;
        size_t after = head.size();
        for (const char* u : kUnits) {
            size_t ul = std::strlen(u);
            if (trimmed.compare(after, ul, u) == 0) return true;
        }
        // 也兼容 "第25 " 或 "第25" 独占一行
        if (after == trimmed.size() || trimmed[after] == ' ' || trimmed[after] == '\t') {
            return true;
        }
        return false;
    };

    if (check_prefix_di(arabic_str) || check_prefix_di(cn_str)) {
        return true;
    }

    // 兼容 "第025章" 等前导零写法
    if (trimmed.rfind("第", 0) == 0) {
        size_t p = 3;
        while (p < trimmed.size() && trimmed[p] == '0') p++;
        if (p > 3 && trimmed.compare(p, arabic_str.size(), arabic_str) == 0) {
            size_t after = p + arabic_str.size();
            for (const char* u : kUnits) {
                if (trimmed.compare(after, std::strlen(u), u) == 0) return true;
            }
        }
    }

    // 兼容 "Chapter 25"
    std::string low = ToLowerAsciiNovel(trimmed);
    if (low.rfind("chapter", 0) == 0) {
        size_t p = 7;
        while (p < low.size() && (low[p] == ' ' || low[p] == '.')) p++;
        if (low.compare(p, arabic_str.size(), arabic_str) == 0) {
            size_t after = p + arabic_str.size();
            if (after == low.size() || !std::isdigit(static_cast<unsigned char>(low[after]))) {
                return true;
            }
        }
    }

    // 兼容纯数字开头短标题："25." / "25、" / "25 "（限制行长避免误命中正文）
    if (trimmed.size() <= 64 && trimmed.rfind(arabic_str, 0) == 0) {
        size_t after = arabic_str.size();
        if (after < trimmed.size()) {
            if (trimmed[after] == '.' || trimmed[after] == ' ' || trimmed[after] == ':' ||
                trimmed.compare(after, 3, "、") == 0 ||
                trimmed.compare(after, 3, "：") == 0) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

std::string SdNovelManager::GetCurrentBook() const {
    std::lock_guard<std::mutex> lock(state_mtx_);
    return current_book_;
}

std::string SdNovelManager::GetCurrentChapter() const {
    std::lock_guard<std::mutex> lock(state_mtx_);
    return current_chapter_;
}

std::string SdNovelManager::ResolveFilename(const std::string& raw_name) {
    std::string name = TrimWhitespace(raw_name);
    if (name.empty()) return "";
    if (!sd_mounted_ && !InitSdCard()) return name;

    auto file_exists = [](const std::string& fname) -> bool {
        std::string full = std::string(MOUNT_POINT) + "/" + fname;
        struct stat st = {};
        return stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    };

    if (file_exists(name)) return name;
    if (!EndsWithTxt(name) && file_exists(name + ".txt")) {
        return name + ".txt";
    }

    // 模糊匹配：例如传入 "明朝那些事儿" 自动匹配 "明朝那些事儿（全集）-当年明月.txt"
    std::string key = ToLowerAsciiNovel(CleanBookTitle(name));
    DIR* dir = opendir(MOUNT_POINT);
    if (!dir) return name;

    std::string best;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string cand = entry->d_name;
        if (!EndsWithTxt(cand)) continue;
        std::string low_cand = ToLowerAsciiNovel(cand);
        if (low_cand.find(key) != std::string::npos) {
            if (best.empty() || cand.size() < best.size()) {
                best = cand;
            }
        }
    }
    closedir(dir);
    return best.empty() ? name : best;
}

std::string SdNovelManager::ListNovels() {
    if (!sd_mounted_ && !InitSdCard()) return "未检测到 SD 卡，请检查接线或插卡。";
    DIR* dir = opendir(MOUNT_POINT);
    if (!dir) return "无法打开 SD 卡目录。";

    std::string list;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (EndsWithTxt(name)) {
            if (!list.empty()) list += "、";
            list += name;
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
    if (fscanf(fp, "%ld", &offset) != 1 || offset < 0) {
        offset = 0;
    }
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

std::string SdNovelManager::LoadChapterName(const std::string& filename) {
    std::string chap_path = std::string(MOUNT_POINT) + "/" + filename + ".chap";
    FILE* fp = fopen(chap_path.c_str(), "rb");
    if (!fp) return "";
    char buf[128] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    return TrimWhitespace(std::string(buf, n));
}

void SdNovelManager::SaveChapterName(const std::string& filename, const std::string& chapter) {
    std::string chap_path = std::string(MOUNT_POINT) + "/" + filename + ".chap";
    FILE* fp = fopen(chap_path.c_str(), "wb");
    if (fp) {
        fwrite(chapter.data(), 1, chapter.size(), fp);
        fclose(fp);
    }
}

bool SdNovelManager::JumpToChapter(const std::string& filename, const std::string& chapter_query,
                                   std::string& out_matched_heading, std::string& out_error) {
    out_matched_heading.clear();
    out_error.clear();

    if (!sd_mounted_ && !InitSdCard()) {
        out_error = "未检测到 SD 卡，无法查找章节。";
        return false;
    }

    std::string resolved = ResolveFilename(filename);
    std::string filepath = std::string(MOUNT_POINT) + "/" + resolved;
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) {
        out_error = "找不到小说文件：" + filename;
        return false;
    }

    std::string query = TrimWhitespace(chapter_query);
    if (query.empty()) {
        fclose(fp);
        out_error = "请提供要跳转的章节名或章节号。";
        return false;
    }

    const int target_num = ExtractChapterNumber(query);
    const std::string arabic_str = target_num > 0 ? std::to_string(target_num) : "";
    const std::string cn_str = target_num > 0 ? IntToChineseNum(target_num) : "";
    const std::string low_query = ToLowerAsciiNovel(query);

    // 使用 8KB 堆缓冲顺序扫描，每 128KB 主动让出 1 个 tick 防止触发看门狗超时
    constexpr size_t kChunkSize = 8192;
    std::vector<char> chunk(kChunkSize);
    std::string line_buf;
    line_buf.reserve(256);

    long file_offset = 0;
    long line_start_offset = 0;
    bool checked_utf8 = false;
    int chunks_read = 0;

    long best_exact_offset = -1;
    std::string best_exact_heading;
    long best_kw_heading_offset = -1;
    std::string best_kw_heading;
    long best_kw_any_offset = -1;
    std::string best_kw_any_heading;

    auto process_line = [&](const std::string& raw_line, long start_off) -> bool {
        std::string trimmed = TrimWhitespace(raw_line);
        if (trimmed.empty()) return false;

        // 1. 章节号精确匹配（第25章 / 第二十五回 / Chapter 25 / 25.）
        if (target_num > 0 && LineMatchesChapterNumber(trimmed, target_num, arabic_str, cn_str)) {
            best_exact_offset = start_off;
            best_exact_heading = trimmed;
            return true;  // 命中精确章节号立即结束扫描
        }

        // 2. 关键词匹配（如 "土木堡之变" / "序章" / "楔子" / 完整章名）
        if (trimmed.size() <= 128) {
            std::string low_line = ToLowerAsciiNovel(trimmed);
            if (low_line.find(low_query) != std::string::npos) {
                if (best_kw_heading_offset < 0 &&
                    (IsChapterHeadingLine(trimmed) || trimmed.size() <= 64)) {
                    best_kw_heading_offset = start_off;
                    best_kw_heading = trimmed;
                    if (target_num == 0 && IsChapterHeadingLine(trimmed)) {
                        return true;  // 纯关键词且命中章节标题行，立即结束
                    }
                } else if (best_kw_any_offset < 0) {
                    best_kw_any_offset = start_off;
                    best_kw_any_heading = query;
                }
            }
        }
        return false;
    };

    bool found_immediate = false;
    while (!found_immediate) {
        size_t n = fread(chunk.data(), 1, kChunkSize, fp);
        if (n == 0) break;

        if (!checked_utf8) {
            checked_utf8 = true;
            size_t check_start = (n >= 3 &&
                                  static_cast<unsigned char>(chunk[0]) == 0xEF &&
                                  static_cast<unsigned char>(chunk[1]) == 0xBB &&
                                  static_cast<unsigned char>(chunk[2]) == 0xBF) ? 3 : 0;
            size_t check_len = std::min<size_t>(n - check_start, 512);
            if (check_len > 0 && !IsLikelyValidUtf8(chunk.data() + check_start, check_len)) {
                fclose(fp);
                out_error = "这本小说不是 UTF-8 编码，请通过小智网页重新上传一次，网页会自动转码后再支持跳转章节。";
                return false;
            }
        }

        for (size_t i = 0; i < n; ++i) {
            char c = chunk[i];
            if (c == '\n') {
                if (process_line(line_buf, line_start_offset)) {
                    found_immediate = true;
                    break;
                }
                line_buf.clear();
                line_start_offset = file_offset + static_cast<long>(i) + 1;
            } else if (c != '\r') {
                if (line_buf.size() < 256) {
                    line_buf.push_back(c);
                }
            }
        }

        file_offset += static_cast<long>(n);
        if (++chunks_read % 16 == 0) {
            vTaskDelay(1);
        }
    }

    if (!found_immediate && !line_buf.empty()) {
        process_line(line_buf, line_start_offset);
    }
    fclose(fp);

    long matched_offset = -1;
    std::string matched_heading;
    if (best_exact_offset >= 0) {
        matched_offset = best_exact_offset;
        matched_heading = best_exact_heading;
    } else if (best_kw_heading_offset >= 0) {
        matched_offset = best_kw_heading_offset;
        matched_heading = best_kw_heading;
    } else if (best_kw_any_offset >= 0) {
        matched_offset = best_kw_any_offset;
        matched_heading = best_kw_any_heading;
    }

    if (matched_offset < 0) {
        out_error = "在《" + CleanBookTitle(resolved) + "》中没有找到“" + query + "”，可以换个章节号或关键词再试试。";
        return false;
    }

    SaveBookmark(resolved, matched_offset);
    if (!matched_heading.empty()) {
        SaveChapterName(resolved, matched_heading);
    }
    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        current_book_ = resolved;
        current_chapter_ = matched_heading;
    }
    out_matched_heading = matched_heading;
    ESP_LOGI(TAG, "Jumped %s -> '%s' at offset %ld", resolved.c_str(),
             matched_heading.c_str(), matched_offset);
    return true;
}

namespace {

// 去掉标点、空格和换行，仅保留文字核心序列用于精确比对云端朗读到了哪一屏
std::string CompactTextForMatch(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t clen = Utf8CharLen(c);
        if (i + clen > s.size()) break;
        if (clen == 1) {
            if (std::isalnum(c)) {
                out.push_back(static_cast<char>(std::tolower(c)));
            }
        } else if (clen == 3) {
            // 仅保留汉字区间 U+4E00..U+9FFF
            unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            uint32_t cp = ((c & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
            if (cp >= 0x4E00 && cp <= 0x9FFF) {
                out.append(s, i, 3);
            }
        }
        i += clen;
    }
    return out;
}

// 从 buf[start_pos..safe_len) 按 240x320 单屏 10 行自然句号切出 1 屏，返回新偏移
size_t CutOneScreenPage(const std::string& buf, size_t start_pos, size_t safe_len,
                        std::string& out_page_text, std::string& out_detected_chapter) {
    out_page_text.clear();
    out_detected_chapter.clear();

    constexpr int kMaxColUnits = 24;
    constexpr int kMaxVisualLines = 10;
    constexpr int kMinCutLines = 6;
    constexpr int kMaxTotalUnits = 210;

    int lines = 1;
    int col = 0;
    int total_units = 0;
    size_t limit_pos = safe_len;
    size_t best_punct_pos = 0;
    size_t best_newline_pos = 0;
    bool prev_was_nl = false;

    size_t i = start_pos;
    while (i < safe_len) {
        unsigned char c = static_cast<unsigned char>(buf[i]);
        size_t clen = Utf8CharLen(c);
        if (i + clen > safe_len) break;

        if (c == '\r') {
            i += 1;
            continue;
        }
        if (c == '\n') {
            if (!prev_was_nl) {
                if (lines >= kMinCutLines) {
                    best_newline_pos = i + 1;
                }
                lines++;
                col = 0;
                prev_was_nl = true;
                if (lines > kMaxVisualLines) {
                    limit_pos = i + 1;
                    break;
                }
            }
            i += 1;
            continue;
        }

        prev_was_nl = false;
        int w = (clen >= 3) ? 2 : 1;
        if (total_units + w > kMaxTotalUnits) {
            limit_pos = i;
            break;
        }
        if (col + w > kMaxColUnits) {
            lines++;
            col = 0;
            if (lines > kMaxVisualLines) {
                limit_pos = i;
                break;
            }
        }
        col += w;
        total_units += w;

        // 记录 6~10 行范围内的自然句尾标点，避免半句话被切断
        if (lines >= kMinCutLines) {
            if (clen == 3) {
                unsigned char b1 = static_cast<unsigned char>(buf[i + 1]);
                unsigned char b2 = static_cast<unsigned char>(buf[i + 2]);
                bool is_end_punct =
                    (c == 0xE3 && b1 == 0x80 && b2 == 0x82) ||  // 。
                    (c == 0xEF && b1 == 0xBC && (b2 == 0x81 || b2 == 0x9F || b2 == 0x9B)) ||  // ！ ？ ；
                    (c == 0xE2 && b1 == 0x80 && b2 == 0x9D);    // ”
                if (is_end_punct) {
                    best_punct_pos = i + 3;
                }
            } else if (clen == 1 && (c == '.' || c == '!' || c == '?' || c == ';')) {
                best_punct_pos = i + 1;
            }
        }
        i += clen;
    }

    size_t cut_pos = limit_pos;
    if (limit_pos < safe_len) {
        if (best_punct_pos > start_pos) {
            cut_pos = best_punct_pos;
        } else if (best_newline_pos > start_pos) {
            cut_pos = best_newline_pos;
        }
    }
    if (cut_pos <= start_pos) {
        cut_pos = std::min(safe_len, start_pos + 320);
    }

    out_page_text.reserve(cut_pos - start_pos);
    std::string cur_line;
    bool last_nl = false;

    for (size_t p = start_pos; p < cut_pos; ++p) {
        char ch = buf[p];
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (!cur_line.empty() && IsChapterHeadingLine(cur_line)) {
                out_detected_chapter = TrimWhitespace(cur_line);
            }
            cur_line.clear();
            if (!last_nl) {
                out_page_text.push_back('\n');
                last_nl = true;
            }
        } else {
            last_nl = false;
            out_page_text.push_back(ch);
            if (cur_line.size() < 128) cur_line.push_back(ch);
        }
    }
    if (!cur_line.empty() && IsChapterHeadingLine(cur_line)) {
        out_detected_chapter = TrimWhitespace(cur_line);
    }
    while (!out_page_text.empty() && (out_page_text.back() == '\n' || out_page_text.back() == ' ')) {
        out_page_text.pop_back();
    }
    return cut_pos;
}

}  // namespace

std::string SdNovelManager::ReadNextPage(const std::string& filename, bool update_display) {
    if (!sd_mounted_ && !InitSdCard()) return "未检测到 SD 卡。";

    std::string resolved = ResolveFilename(filename);
    std::string filepath = std::string(MOUNT_POINT) + "/" + resolved;
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return "找不到小说文件：" + filename;

    // 模式一（自动连播）：单次读取最多 3 屏（约 300 汉字 / 55~65 秒连播），云端一口气朗读，
    // 固件在本地根据语音句子自动无缝翻屏，大幅减少换页停顿卡顿。
    // 模式二（单页手动）：单次读 1 屏，读完停下等你说话。
    const int target_screens = auto_reading_.load() ? 3 : 1;
    const size_t window_bytes = (target_screens > 1) ? 2048 : 1024;

    long offset = LoadBookmark(resolved);
    std::string buf(window_bytes, '\0');
    size_t read_len = 0;
    size_t start_pos = 0;

    while (true) {
        fseek(fp, offset, SEEK_SET);
        read_len = fread(buf.data(), 1, window_bytes, fp);
        if (read_len == 0) {
            fclose(fp);
            StopReading(true);
            return "这本小说已经全部读完了。";
        }
        start_pos = 0;
        if (offset == 0 && read_len >= 3 &&
            static_cast<unsigned char>(buf[0]) == 0xEF &&
            static_cast<unsigned char>(buf[1]) == 0xBB &&
            static_cast<unsigned char>(buf[2]) == 0xBF) {
            start_pos = 3;
        }
        while (start_pos < read_len && (buf[start_pos] == '\r' || buf[start_pos] == '\n')) {
            start_pos++;
        }
        if (start_pos < read_len) {
            break;
        }
        offset += static_cast<long>(read_len);
    }
    fclose(fp);

    // 去掉窗口末尾可能被切断的不完整多字节 UTF-8 字符
    size_t safe_len = read_len;
    if (read_len == window_bytes) {
        while (safe_len > start_pos &&
               (static_cast<unsigned char>(buf[safe_len - 1]) & 0xC0) == 0x80) {
            safe_len--;
        }
        if (safe_len > start_pos &&
            (static_cast<unsigned char>(buf[safe_len - 1]) & 0x80) != 0) {
            safe_len--;
        }
        if (safe_len <= start_pos) safe_len = read_len;
    }

    if (!IsLikelyValidUtf8(buf.data() + start_pos, safe_len - start_pos)) {
        StopReading(true);
        return "这本小说不是 UTF-8 编码，请通过小智网页重新上传一次，网页会自动帮您转码。";
    }

    std::string running_chapter;
    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        if (current_book_ != resolved) {
            current_book_ = resolved;
            current_chapter_.clear();
        }
        if (current_chapter_.empty()) {
            current_chapter_ = LoadChapterName(resolved);
        }
        running_chapter = current_chapter_;
    }

    std::vector<ScreenPage> pages;
    pages.reserve(static_cast<size_t>(target_screens));
    std::string combined_text;
    size_t cursor = start_pos;
    size_t cum_compact = 0;

    for (int s = 0; s < target_screens; ++s) {
        while (cursor < safe_len && (buf[cursor] == '\r' || buf[cursor] == '\n')) {
            cursor++;
        }
        if (cursor >= safe_len) break;

        // 防止在窗口末尾切出不完整的半屏（若未到文件末尾且剩余字节太少，留给下一批）
        if (s > 0 && read_len == window_bytes && (safe_len - cursor) < 420) {
            break;
        }

        std::string page_text;
        std::string detected_chap;
        size_t next_cursor = CutOneScreenPage(buf, cursor, safe_len, page_text, detected_chap);
        if (page_text.empty()) {
            cursor = next_cursor;
            continue;
        }

        if (!detected_chap.empty()) {
            running_chapter = detected_chap;
        }

        ScreenPage sp;
        sp.body = page_text;
        sp.compact_body = CompactTextForMatch(page_text);
        sp.chapter = running_chapter;
        sp.footer = BuildFooterText(resolved, running_chapter);
        sp.end_offset = offset + static_cast<long>(next_cursor);
        cum_compact += sp.compact_body.size();
        sp.cumulative_compact_bytes = cum_compact;
        pages.push_back(std::move(sp));

        if (!combined_text.empty()) combined_text.push_back('\n');
        combined_text += page_text;
        cursor = next_cursor;
    }

    if (pages.empty()) {
        StopReading(true);
        return "这本小说已经全部读完了。";
    }

    const std::string first_footer = pages[0].footer;
    const std::string first_body = pages[0].body;
    const std::string first_chapter = pages[0].chapter;
    const long first_end_offset = pages[0].end_offset;

    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        current_book_ = resolved;
        current_chapter_ = first_chapter;
        batch_pages_ = std::move(pages);
        batch_page_idx_ = 0;
        batch_spoken_compact_bytes_ = 0;
    }

    SaveBookmark(resolved, first_end_offset);
    if (!first_chapter.empty()) {
        SaveChapterName(resolved, first_chapter);
    }

    if (update_display) {
        reading_session_.store(true);
        Application::GetInstance().Schedule([footer = first_footer, body = first_body]() {
            auto display = Board::GetInstance().GetDisplay();
            if (display && SdNovelManager::GetInstance().IsReadingSession()) {
                display->ShowNovelPage(footer, body);
            }
        });
    }

    return combined_text;
}

void SdNovelManager::OnSpokenSentence(const std::string& sentence) {
    if (!reading_session_.load() || sentence.empty()) return;
    if (sentence[0] == '%') return;

    std::string compact_sent = CompactTextForMatch(sentence);
    if (compact_sent.empty()) return;

    std::string next_footer;
    std::string next_body;
    std::string book_to_save;
    std::string chap_to_save;
    long offset_to_save = -1;

    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        if (batch_pages_.size() <= 1 || batch_page_idx_ + 1 >= batch_pages_.size()) {
            return;
        }

        size_t target_idx = batch_page_idx_;

        // 1. 优先用句子开头的 2~4 个汉字（6~12 字节）精确匹配后续屏的正文
        if (compact_sent.size() >= 6) {
            size_t probe_len = std::min<size_t>(compact_sent.size(), 12);
            size_t aligned = 0;
            while (aligned < probe_len) {
                size_t cl = Utf8CharLen(static_cast<unsigned char>(compact_sent[aligned]));
                if (aligned + cl > probe_len) break;
                aligned += cl;
            }
            if (aligned >= 6) {
                std::string probe = compact_sent.substr(0, aligned);
                for (size_t idx = batch_page_idx_ + 1; idx < batch_pages_.size(); ++idx) {
                    if (batch_pages_[idx].compact_body.find(probe) != std::string::npos) {
                        target_idx = idx;
                        break;
                    }
                }
            }
        }

        // 2. 兜底按累计已朗读字数自动翻屏（防止云端偶发改字漏匹配）
        batch_spoken_compact_bytes_ += compact_sent.size();
        if (target_idx == batch_page_idx_) {
            size_t cur_thresh = batch_pages_[batch_page_idx_].cumulative_compact_bytes;
            if (cur_thresh > 0 && batch_spoken_compact_bytes_ > cur_thresh + 6) {
                target_idx = batch_page_idx_ + 1;
            }
        }

        if (target_idx > batch_page_idx_ && target_idx < batch_pages_.size()) {
            batch_page_idx_ = target_idx;
            const auto& page = batch_pages_[batch_page_idx_];
            next_footer = page.footer;
            next_body = page.body;
            current_chapter_ = page.chapter;
            book_to_save = current_book_;
            chap_to_save = page.chapter;
            offset_to_save = page.end_offset;
        }
    }

    if (offset_to_save >= 0 && !book_to_save.empty()) {
        SaveBookmark(book_to_save, offset_to_save);
        if (!chap_to_save.empty()) {
            SaveChapterName(book_to_save, chap_to_save);
        }
        auto display = Board::GetInstance().GetDisplay();
        if (display && reading_session_.load()) {
            display->ShowNovelPage(next_footer, next_body);
        }
    }
}

void SdNovelManager::CommitBatchBookmark() {
    std::string book_to_save;
    std::string chap_to_save;
    long offset_to_save = -1;
    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        if (!batch_pages_.empty() && !current_book_.empty()) {
            const auto& last_page = batch_pages_.back();
            book_to_save = current_book_;
            chap_to_save = last_page.chapter;
            offset_to_save = last_page.end_offset;
            current_chapter_ = last_page.chapter;
            batch_page_idx_ = batch_pages_.size() - 1;
        }
    }
    if (offset_to_save >= 0 && !book_to_save.empty()) {
        SaveBookmark(book_to_save, offset_to_save);
        if (!chap_to_save.empty()) {
            SaveChapterName(book_to_save, chap_to_save);
        }
    }
}

void SdNovelManager::SetAutoRead(bool enable, const std::string& filename) {
    auto_reading_.store(enable);
    if (!enable) {
        pending_next_page_.store(false);
    }
    if (!filename.empty()) {
        std::string resolved = ResolveFilename(filename);
        std::lock_guard<std::mutex> lock(state_mtx_);
        if (current_book_ != resolved) {
            current_book_ = resolved;
            current_chapter_ = LoadChapterName(resolved);
        }
    }
}

void SdNovelManager::StopReading(bool hide_ui) {
    auto_reading_.store(false);
    pending_next_page_.store(false);
    bool was_reading = reading_session_.exchange(false);
    {
        std::lock_guard<std::mutex> lock(state_mtx_);
        batch_pages_.clear();
        batch_page_idx_ = 0;
        batch_spoken_compact_bytes_ = 0;
    }
    if (hide_ui) {
        Application::GetInstance().Schedule([was_reading]() {
            auto display = Board::GetInstance().GetDisplay();
            if (display && (was_reading || display->IsNovelPageVisible())) {
                display->HideNovelPage();
            }
        });
    }
}
