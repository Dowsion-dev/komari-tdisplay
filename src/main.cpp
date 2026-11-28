// Komari 探针副屏 —— LILYGO T-Display-S3
// 数据：Komari JSON-RPC (/api/rpc2) common:getNodes + common:getNodesLatestStatus
// 布局：Sparkline TUI 风格，320x170 横屏
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <time.h>
#include <vector>
#include <algorithm>

#include "config.h"
#include "fonts/Nunito12.h"
#include "fonts/Nunito14.h"
#include "fonts/Nunito26.h"
#include "qrcode.h"  // ESP-IDF 自带的二维码编码器

// config.h 里的 WiFi / Komari 只是默认值；屏幕配网保存后以 NVS 里的为准
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef WIFI_SSID_2
#define WIFI_SSID_2 ""
#endif
#ifndef WIFI_PASSWORD_2
#define WIFI_PASSWORD_2 ""
#endif
#ifndef KOMARI_URL
#define KOMARI_URL ""
#endif
#ifndef KOMARI_API_KEY
#define KOMARI_API_KEY ""
#endif
#ifndef PING_TASK_NAME
#define PING_TASK_NAME ""
#endif
#ifndef SCREEN_ROTATION
#define SCREEN_ROTATION 1
#endif
#ifndef SCREEN_OFF_POWER_DOWN_MIN
#define SCREEN_OFF_POWER_DOWN_MIN 30
#endif
#ifndef REFRESH_MS
#define REFRESH_MS 1000
#endif

// ---------------- 硬件 ----------------
static const int PIN_POWER_ON = 15;
static const int PIN_BL = 38;
static const int PIN_BTN_PREV = 14;  // KEY 键，长按切换亮度
static const int PIN_BTN_NEXT = 0;   // BOOT 键

static const int W = 320;
static const int H = 170;

// ---------------- 配色 ----------------
static const uint16_t C_BG = TFT_BLACK;
static const uint16_t C_FG = 0xEF7D;     // 主文字
static const uint16_t C_DIM = 0x8C51;    // 标签
static const uint16_t C_FAINT = 0x3186;  // 分隔线 / 进度条底纹
static const uint16_t C_BAR = 0xD69A;    // 进度条 / 柱状图
static const uint16_t C_PAGE = 0x52AA;   // 页码
static const uint16_t C_OK = 0x47E9;
static const uint16_t C_WARN = 0xFD20;
static const uint16_t C_BAD = 0xF9A6;

// ---------------- 数据 ----------------
static const int HIST = 120;

struct Node {
  String uuid, name, cpu;
  int weight = 0;
  int64_t expire = 0;  // Unix 秒，0 = 未设置。不用 time_t：它在这块板子上是 32 位，2038 年后会溢出

  bool hasStatus = false;
  bool online = false;
  float cpuPct = 0, load1 = 0, load5 = 0, load15 = 0;
  int64_t ram = 0, ramTotal = 0, disk = 0, diskTotal = 0;
  int64_t netIn = 0, netOut = 0, totalUp = 0, totalDown = 0, uptime = 0;
  int pingMs = -1;
  float loss = -1;

  uint32_t histIn[HIST] = {0};
  uint32_t histOut[HIST] = {0};
  int histHead = 0, histCount = 0;
};

static std::vector<Node> nodes;
static SemaphoreHandle_t dataMutex;
static volatile int current = 0;
static volatile bool netPaused = false;  // 息屏时暂停请求
static String lastError;
static uint32_t lastOkMs = 0;
static String savedUuid;

// 生效中的配置：NVS（配网页面保存的）优先，其次是 config.h
struct WifiProfile {
  String ssid, pass;
};
static WifiProfile cfgWifi[2];
static String cfgUrl, cfgKey;
static void stopPriorityScan();

static TFT_eSPI tft;
static TFT_eSprite spr(&tft);
static Preferences prefs;

static const uint8_t BRIGHTNESS[] = {255, 140, 60, 20};
static int brightnessIdx = 0;

// ---------------- 工具函数 ----------------
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

// 解析 "2026-12-01T00:00:00Z" / "2026-12-01T00:00:00.123+08:00"
static int64_t parseIso8601(const char *s) {
  if (!s || !*s) return 0;
  int Y, M, D, h = 0, mi = 0, sec = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &sec) < 3) return 0;
  if (Y <= 1970) return 0;
  int64_t t = daysFromCivil(Y, M, D) * 86400 + h * 3600 + mi * 60 + sec;
  const char *tz = strchr(s, 'T');
  if (tz) {
    tz += 9;  // 跳过 "Thh:mm:ss"
    while (*tz == '.' || isdigit((unsigned char)*tz)) tz++;
    if (*tz == '+' || *tz == '-') {
      int oh = 0, om = 0;
      sscanf(tz + 1, "%d:%d", &oh, &om);
      int off = oh * 3600 + om * 60;
      t -= (*tz == '+') ? off : -off;
    }
  }
  return t;
}

// 380M / 4.1G / 16.8G
static String fmtBytes(double v) {
  static const char units[] = {'B', 'K', 'M', 'G', 'T', 'P'};
  int u = 0;
  while (v >= 1000 && u < 5) {
    v /= 1024;
    u++;
  }
  char buf[16];
  if (u == 0) snprintf(buf, sizeof buf, "%dB", (int)v);
  else if (v < 100) snprintf(buf, sizeof buf, "%.1f%c", v, units[u]);
  else snprintf(buf, sizeof buf, "%.0f%c", v, units[u]);
  return buf;
}

static String fmtDuration(int64_t s) {
  char buf[16];
  if (s >= 86400) snprintf(buf, sizeof buf, "%lldd", (long long)(s / 86400));
  else if (s >= 3600) snprintf(buf, sizeof buf, "%lldh", (long long)(s / 3600));
  else snprintf(buf, sizeof buf, "%lldm", (long long)(s / 60));
  return buf;
}

// ---------------- 网络 ----------------
static WiFiClientSecure tlsClient;
static WiFiClient plainClient;
static HTTPClient http;

// 返回 true 时 doc["result"] 可用；否则 lastError 写入原因
static bool rpcCall(const char *method, JsonDocument &doc, String &lastError) {
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "WiFi disconnected";
    return false;
  }
  String url = cfgUrl + "/api/rpc2";
  bool tls = url.startsWith("https://");
  http.setReuse(true);
  http.setConnectTimeout(5000);
  http.setTimeout(6000);
  bool ok = tls ? http.begin(tlsClient, url) : http.begin(plainClient, url);
  if (!ok) {
    lastError = "bad Komari URL";
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  if (cfgKey.length()) http.addHeader("Authorization", "Bearer " + cfgKey);

  String body = String("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"") + method + "\",\"params\":{}}";
  int code = http.POST(body);
  if (code != 200) {
    lastError = code < 0 ? String("HTTP ") + http.errorToString(code) : String("HTTP ") + code;
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();

  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    lastError = String("JSON ") + err.c_str();
    return false;
  }
  if (!doc["error"].isNull()) {
    lastError = String("RPC ") + (const char *)(doc["error"]["message"] | "error");
    return false;
  }
  if (!doc["result"].is<JsonObject>()) {
    lastError = "RPC empty result";
    return false;
  }
  return true;
}

// 和主页保持一致要排除的节点：
// - Komari 后台勾了「隐藏」的（用 API Key 访问时接口仍会返回它们）
// - 主题设置里的 hiddenNodes（horizon 等主题在前端自行隐藏，接口不会过滤）
static std::vector<String> themeHiddenNodes() {
  std::vector<String> out;
  JsonDocument doc;
  String ignored;
  if (!rpcCall("common:getPublicInfo", doc, ignored)) return out;  // 拿不到就不过滤，不影响主流程
  for (JsonVariant v : doc["result"]["theme_settings"]["hiddenNodes"].as<JsonArray>()) {
    const char *uuid = v.as<const char *>();
    if (uuid) out.push_back(uuid);
  }
  return out;
}

static bool fetchNodes(String &err) {
  std::vector<String> hidden = themeHiddenNodes();
  JsonDocument doc;
  if (!rpcCall("common:getNodes", doc, err)) return false;

  std::vector<Node> fresh;
  for (JsonPair kv : doc["result"].as<JsonObject>()) {
    JsonObject o = kv.value().as<JsonObject>();
    if (o["hidden"] | false) continue;
    if (std::find(hidden.begin(), hidden.end(), String(kv.key().c_str())) != hidden.end()) continue;
    Node n;
    n.uuid = kv.key().c_str();
    n.name = (const char *)(o["name"] | "");
    n.cpu = (const char *)(o["cpu_name"] | "");
    n.weight = o["weight"] | 0;
    n.expire = parseIso8601(o["expired_at"] | "");
    n.cpu.trim();
    fresh.push_back(n);
  }
  std::sort(fresh.begin(), fresh.end(), [](const Node &a, const Node &b) {
    if (a.weight != b.weight) return a.weight < b.weight;
    return a.name < b.name;
  });

  xSemaphoreTake(dataMutex, portMAX_DELAY);
  String curUuid = (current < (int)nodes.size()) ? nodes[current].uuid : savedUuid;
  // 保留已有的状态与流量历史
  for (Node &n : fresh) {
    for (const Node &old : nodes) {
      if (old.uuid != n.uuid) continue;
      String name = n.name, cpu = n.cpu;
      int weight = n.weight;
      int64_t expire = n.expire;
      n = old;
      n.name = name; n.cpu = cpu; n.weight = weight; n.expire = expire;
      break;
    }
  }
  nodes.swap(fresh);
  current = 0;
  for (int i = 0; i < (int)nodes.size(); i++)
    if (nodes[i].uuid == curUuid) current = i;
  xSemaphoreGive(dataMutex);
  return true;
}

static bool fetchStatus(String &err) {
  JsonDocument doc;
  if (!rpcCall("common:getNodesLatestStatus", doc, err)) return false;
  JsonObject res = doc["result"].as<JsonObject>();

  xSemaphoreTake(dataMutex, portMAX_DELAY);
  for (Node &n : nodes) {
    JsonObject s = res[n.uuid];
    if (s.isNull()) {
      n.online = false;
      continue;
    }
    n.hasStatus = true;
    n.online = s["online"] | false;
    n.cpuPct = s["cpu"] | 0.0f;
    n.load1 = s["load"] | 0.0f;
    n.load5 = s["load5"] | 0.0f;
    n.load15 = s["load15"] | 0.0f;
    n.ram = s["ram"] | 0LL;
    n.ramTotal = s["ram_total"] | 0LL;
    n.disk = s["disk"] | 0LL;
    n.diskTotal = s["disk_total"] | 0LL;
    n.netIn = n.online ? (s["net_in"] | 0LL) : 0;
    n.netOut = n.online ? (s["net_out"] | 0LL) : 0;
    n.totalUp = s["net_total_up"] | 0LL;
    n.totalDown = s["net_total_down"] | 0LL;
    n.uptime = s["uptime"] | 0LL;

    n.pingMs = -1;
    n.loss = -1;
    for (JsonPair p : s["ping"].as<JsonObject>()) {
      const char *tname = p.value()["name"] | "";
      if (strlen(PING_TASK_NAME) > 0 && strcmp(tname, PING_TASK_NAME) != 0) continue;
      n.pingMs = p.value()["latest"] | -1;
      n.loss = p.value()["loss"] | -1.0f;
      break;
    }

    n.histIn[n.histHead] = (uint32_t)std::min<int64_t>(n.netIn, UINT32_MAX);
    n.histOut[n.histHead] = (uint32_t)std::min<int64_t>(n.netOut, UINT32_MAX);
    n.histHead = (n.histHead + 1) % HIST;
    if (n.histCount < HIST) n.histCount++;
  }
  xSemaphoreGive(dataMutex);
  return true;
}

static void netTask(void *) {
  uint32_t lastNodes = 0;
  for (;;) {
    if (netPaused) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    uint32_t start = millis();
    bool ok = true;
    String err;
    if (nodes.empty() || millis() - lastNodes > 5 * 60 * 1000) {
      ok = fetchNodes(err);
      if (ok) lastNodes = millis();
    }
    if (ok && !nodes.empty()) ok = fetchStatus(err);
    // lastError 在渲染线程里也会读，统一在锁内更新
    xSemaphoreTake(dataMutex, portMAX_DELAY);
    if (ok) lastOkMs = millis();
    lastError = ok ? String() : err;
    xSemaphoreGive(dataMutex);
    uint32_t spent = millis() - start;
    vTaskDelay(pdMS_TO_TICKS(spent < REFRESH_MS ? REFRESH_MS - spent : 50));
  }
}

// ---------------- 绘制 ----------------
// 抗锯齿字体 Nunito（tools/make_vlw.py 生成）；F_TINY 是内置 8px 点阵字，只用于红色错误条
enum Font { F_TINY, F_SMALL, F_MAIN, F_BIG };

static void useFont(Font f) {
  static int loaded = -1;
  if (loaded == f) return;
  if (loaded > F_TINY) spr.unloadFont();
  if (f == F_SMALL) spr.loadFont(Nunito12);
  else if (f == F_MAIN) spr.loadFont(Nunito14);
  else if (f == F_BIG) spr.loadFont(Nunito26);
  else spr.setTextFont(1);
  loaded = f;
}

static int textW(const String &s, Font f = F_MAIN) {
  useFont(f);
  return spr.textWidth(s);
}

// y 对 TL/TC/TR 是文字框顶部（保持和原 16px 字体同样的视觉位置），对 *_BASELINE 是基线
static void text(const String &s, int x, int y, uint16_t color, uint8_t datum = TL_DATUM, Font f = F_MAIN) {
  useFont(f);
  spr.setTextColor(color, C_BG);  // 背景色用于抗锯齿混色
  spr.setTextDatum(datum);
  if (datum <= TR_DATUM) y += (f == F_SMALL) ? 3 : (f == F_MAIN) ? 2 : 0;
  spr.drawString(s, x, y);
}

// 优先用 14px 字体，放不下退回 12px
static void textFit(const String &s, int x, int y, int maxW, uint16_t color) {
  if (textW(s) <= maxW) text(s, x, y, color);
  else text(s, x, y, color, TL_DATUM, F_SMALL);
}

static void arrow(int x, int y, bool down, uint16_t color) {
  if (down) {
    spr.drawFastVLine(x + 3, y + 2, 5, color);
    spr.fillTriangle(x, y + 6, x + 6, y + 6, x + 3, y + 11, color);
  } else {
    spr.fillTriangle(x + 3, y + 2, x, y + 7, x + 6, y + 7, color);
    spr.drawFastVLine(x + 3, y + 7, 5, color);
  }
}

static uint16_t usageColor(float pct) {
  if (pct >= 90) return C_BAD;
  if (pct >= 75) return C_WARN;
  return C_BAR;
}

static void bar(int x, int y, int w, int h, float pct) {
  for (int i = x; i < x + w; i += 2)
    for (int j = y; j < y + h; j += 2) spr.drawPixel(i, j, C_FAINT);
  int fw = (int)(w * constrain(pct, 0.0f, 100.0f) / 100.0f + 0.5f);
  if (pct > 0 && fw < 2) fw = 2;
  spr.fillRect(x, y, fw, h, usageColor(pct));
}

static void column(int x, int w, const char *label, float pct, const String &detail) {
  text(label, x, 56, C_DIM);
  char buf[12];
  snprintf(buf, sizeof buf, "%.1f%%", pct);
  text(buf, x + w, 56, C_FG, TR_DATUM);
  int bx = x + textW(label) + 6;
  int bw = x + w - textW(buf) - 6 - bx;
  bar(bx, 61, bw, 7, pct);
  textFit(detail, x, 76, w, C_FG);
}

static void sparkline(const Node &n, int x, int y, int w, int h) {
  const int step = 3;  // 2px 柱 + 1px 间隔
  int count = std::min(n.histCount, w / step);
  uint32_t peak = 1024;
  for (int i = 0; i < count; i++) {
    int idx = (n.histHead - 1 - i + HIST) % HIST;
    peak = std::max(peak, n.histIn[idx] + n.histOut[idx]);
  }
  spr.drawFastHLine(x, y + h, w, C_FAINT);
  for (int i = 0; i < count; i++) {
    int idx = (n.histHead - 1 - i + HIST) % HIST;
    int bx = x + w - (i + 1) * step;
    int hin = (int)((uint64_t)n.histIn[idx] * h / peak);
    int hout = (int)((uint64_t)n.histOut[idx] * h / peak);
    if (hin + hout == 0) continue;
    spr.fillRect(bx, y + h - hin, 2, hin, C_BAR);
    spr.fillRect(bx, y + h - hin - hout, 2, hout, C_DIM);
  }
}

// 放不下时循环横向滚动；每轮回到开头停 1.5 秒，文字变化（切换机器）时从头开始
struct Marquee {
  String text;
  int offset = 0;
  uint32_t pauseUntil = 0;
};
static Marquee nameMarquee, cpuMarquee;

static void drawMarquee(Marquee &m, const String &s, int x, int y, int w, uint16_t color) {
  if (s != m.text) {
    m.text = s;
    m.offset = 0;
    m.pauseUntil = millis() + 1500;
  }
  int tw = textW(s);
  spr.setViewport(x, y, w, 20);
  if (tw <= w) {
    text(s, 0, 0, color);
  } else {
    const int gap = 40;
    if (millis() > m.pauseUntil) {
      m.offset = (m.offset + 1) % (tw + gap);
      if (m.offset == 0) m.pauseUntil = millis() + 1500;
    }
    text(s, -m.offset, 0, color);
    text(s, -m.offset + tw + gap, 0, color);
  }
  spr.resetViewport();
}

static void drawMessage(const String &title, const String &sub) {
  spr.fillSprite(C_BG);
  text(title, W / 2, H / 2 - 12, C_FG, MC_DATUM, F_BIG);
  text(sub, W / 2, H / 2 + 16, C_DIM, MC_DATUM);
  spr.pushSprite(0, 0);
}

// 与确认预览相同的 10x8 灰度图标：家庭 WiFi / 手机热点，无边框、无数字。
static void drawWifiIndicator(int x, int y) {
  static const uint8_t icon[2][80] = {
    {0, 17, 153, 221, 237, 237, 221, 153, 17, 0, 77, 213, 149, 73, 76, 76, 73, 149, 213, 77, 223, 81, 85, 206, 213, 213, 206, 85, 81, 223, 5, 126, 227, 74, 77, 77, 74, 227, 126, 5, 0, 70, 62, 181, 227, 227, 181, 62, 70, 0, 4, 0, 73, 147, 1, 0, 147, 73, 0, 4, 0, 2, 0, 0, 143, 157, 0, 0, 3, 0, 0, 0, 4, 4, 197, 215, 4, 3, 0, 0},
    {43, 210, 237, 241, 242, 238, 199, 28, 5, 2, 210, 128, 26, 13, 7, 7, 142, 180, 0, 3, 235, 6, 0, 75, 175, 184, 50, 229, 127, 0, 238, 33, 72, 229, 97, 84, 60, 217, 202, 146, 114, 209, 221, 76, 65, 94, 214, 118, 14, 236, 0, 86, 241, 51, 149, 175, 90, 0, 10, 233, 6, 0, 125, 195, 23, 7, 10, 29, 144, 191, 1, 5, 5, 159, 234, 241, 241, 231, 193, 30}
  };
  int profile = -1;
  if (WiFi.status() == WL_CONNECTED) {
    const String ssid = WiFi.SSID();
    if (ssid == cfgWifi[0].ssid) profile = 0;
    else if (!cfgWifi[1].ssid.isEmpty() && ssid == cfgWifi[1].ssid) profile = 1;
  }
  if (profile < 0) {
    spr.drawFastHLine(x + 2, y + 4, 6, C_DIM);
    return;
  }
  for (int i = 0; i < 80; ++i) {
    const uint16_t a = icon[profile][i];
    const uint16_t color = (((C_DIM >> 11) * a / 255) << 11) |
                           ((((C_DIM >> 5) & 63) * a / 255) << 5) |
                           ((C_DIM & 31) * a / 255);
    spr.drawPixel(x + i % 10, y + i / 10, color);
  }
}

static void drawDashboard() {
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  if (nodes.empty()) {
    String msg = lastError.isEmpty() ? String("loading nodes...") : lastError;
    xSemaphoreGive(dataMutex);
    drawMessage("Komari", msg);
    return;
  }
  if (current >= (int)nodes.size()) current = 0;
  const Node n = nodes[current];  // 拷贝一份再画，避免长时间持锁
  const int total = nodes.size();
  const int idx = current;
  const String err = lastError;
  xSemaphoreGive(dataMutex);

  spr.fillSprite(C_BG);
  const int L = 8, R = W - 8;

  // ---- 第一行：名称 / 序号 + 时钟 ----
  struct tm tmv;
  char clock[12] = "--:--:--";
  if (getLocalTime(&tmv, 0)) strftime(clock, sizeof clock, "%H:%M:%S", &tmv);
  text(clock, R, 6, C_FG, TR_DATUM);
  int clockX = R - textW(clock) - 8;
  char page[12];
  snprintf(page, sizeof page, "%d/%d", idx + 1, total);
  text(page, clockX, 7, C_PAGE, TR_DATUM, F_SMALL);
  const int wifiRight = clockX - textW(page, F_SMALL) - 8;
  drawWifiIndicator(wifiRight - 10, 11);
  int titleW = wifiRight - 10 - 8 - L;
  drawMarquee(nameMarquee, n.name, L, 6, titleW, C_FG);

  // ---- 第二行：CPU 型号（滚动）/ 在线 / 到期 ----
  int64_t now = time(nullptr);
  String exp = "expire --";  // 仅在时间还没同步时出现
  uint16_t expColor = C_DIM;
  if (n.expire == 0) {
    exp = "expire ∞";  // 没填到期时间，视为长期有效
  } else if (now > 1700000000) {
    long days = (long)((n.expire - now) / 86400);
    if (n.expire < now) { exp = "expired"; expColor = C_BAD; }
    else if (days > 3650) exp = "expire \u221e";  // 长期有效
    else { exp = "expire " + String(days) + "d"; if (days <= 7) expColor = C_WARN; }
  }
  text(exp, R, 26, expColor, TR_DATUM);
  // 按最长可能的文字预留固定槽位，方块和 online 文字位置不随内容变化
  static const int boxX = R - textW("expire 0000d") - 12 - textW("online 0000d") - 12;
  spr.fillRect(boxX, 31, 7, 7, n.online ? C_OK : C_BAD);  // 7x7 实心方块：绿 = 在线，红 = 离线
  String up = n.online ? "online " + fmtDuration(n.uptime) : String("offline");
  text(up, boxX + 12, 26, C_DIM);
  drawMarquee(cpuMarquee, n.cpu, L, 26, boxX - 10 - L, C_DIM);

  spr.drawFastHLine(L, 47, R - L, C_FAINT);

  // ---- 中部三栏：CPU / RAM / DISK ----
  const int colW = (R - L - 2 * 13) / 3;
  const int c1 = L, c2 = L + colW + 13, c3 = L + 2 * (colW + 13);
  char load[24];
  snprintf(load, sizeof load, "%.2f %.2f %.2f", n.load1, n.load5, n.load15);
  float ramPct = n.ramTotal ? 100.0f * n.ram / n.ramTotal : 0;
  float diskPct = n.diskTotal ? 100.0f * n.disk / n.diskTotal : 0;
  column(c1, colW, "CPU", n.cpuPct, load);
  column(c2, colW, "RAM", ramPct, fmtBytes(n.ram) + " / " + fmtBytes(n.ramTotal));
  column(c3, colW, "DISK", diskPct, fmtBytes(n.disk) + " / " + fmtBytes(n.diskTotal));
  spr.drawFastVLine(c2 - 7, 54, 40, C_FAINT);
  spr.drawFastVLine(c3 - 7, 54, 40, C_FAINT);

  spr.drawFastHLine(L, 99, R - L, C_FAINT);

  // ---- 底部：网络 + 柱状图 / PING / LOSS ----
  const int panelX = c3 - 3;  // 竖线落在 panelX - 4，与 DISK 左侧分割线 (c3 - 7) 对齐
  text("NET", L, 104, C_DIM);
  int sx = L + 38;
  arrow(sx, 104, true, C_FG);
  text(fmtBytes(n.netIn), sx + 10, 104, C_FG);
  sx += 76;
  arrow(sx, 104, false, C_FG);
  text(fmtBytes(n.netOut), sx + 10, 104, C_FG);

  sparkline(n, L, 123, panelX - 10 - L, 24);

  int tx = L;
  arrow(tx, 151, true, C_DIM);
  text(fmtBytes(n.totalDown), tx + 10, 151, C_DIM);
  tx += 76;
  arrow(tx, 151, false, C_DIM);
  text(fmtBytes(n.totalUp), tx + 10, 151, C_DIM);


  spr.drawFastVLine(panelX - 4, 104, 62, C_FAINT);
  text("PING", panelX + 4, 112, C_DIM);
  String ping = n.pingMs >= 0 ? String(n.pingMs) + "ms" : String("--");
  uint16_t pingColor = n.pingMs < 0 ? C_DIM : n.pingMs > 300 ? C_WARN : C_FG;
  text(ping, R, 112, pingColor, TR_DATUM);
  spr.drawFastHLine(panelX + 4, 133, R - panelX - 4, C_FAINT);
  text("LOSS", panelX + 4, 142, C_DIM);
  String loss = n.loss >= 0 ? String((int)(n.loss + 0.5f)) + "%" : String("--");
  uint16_t lossColor = n.loss < 0 ? C_DIM : n.loss >= 20 ? C_BAD : n.loss >= 5 ? C_WARN : C_FG;
  text(loss, R, 142, lossColor, TR_DATUM);

  // 超过 10 秒没拿到新数据时，在底部提示错误原因
  if (!err.isEmpty() && millis() - lastOkMs > 10000) {
    spr.fillRect(0, H - 14, W, 14, C_BAD);
    useFont(F_TINY);
    spr.setTextColor(TFT_WHITE);
    spr.setTextDatum(TL_DATUM);
    spr.drawString("! " + err, L, H - 11);
  }

  spr.pushSprite(0, 0);
}

// ---------------- 按键 ----------------
struct Button {
  int pin;
  uint32_t longMs;
  uint32_t midMs;  // 大于 0 时，按住超过 midMs 但没到 longMs 就松开，算作中按
  Button(int p, uint32_t l, uint32_t m = 0) : pin(p), longMs(l), midMs(m) {}
  bool down = false;
  uint32_t since = 0;
  bool longFired = false;
};
static Button btnPrev{PIN_BTN_PREV, 3000, 700};  // KEY：按 0.7 秒松开切换亮度，长按 3 秒关机
static Button btnNext{PIN_BTN_NEXT, 3000};       // BOOT：长按 3 秒进入配网

static void setBrightness(int i) {
  brightnessIdx = i % sizeof(BRIGHTNESS);
  ledcWrite(0, BRIGHTNESS[brightnessIdx]);
}

static void switchNode(int delta) {
  xSemaphoreTake(dataMutex, portMAX_DELAY);
  if (!nodes.empty()) {
    current = (current + delta + nodes.size()) % nodes.size();
    prefs.putString("uuid", nodes[current].uuid);
  }
  xSemaphoreGive(dataMutex);
}

// 返回 1 = 短按，2 = 长按（按住期间触发），3 = 中按（松开时触发）
static int pollButton(Button &b) {
  bool pressed = digitalRead(b.pin) == LOW;
  uint32_t now = millis();
  int ev = 0;
  if (pressed && !b.down) {
    b.down = true;
    b.since = now;
    b.longFired = false;
  } else if (pressed && b.down && !b.longFired && now - b.since > b.longMs) {
    b.longFired = true;
    ev = 2;
  } else if (!pressed && b.down) {
    b.down = false;
    if (!b.longFired && now - b.since > 30) ev = (b.midMs && now - b.since >= b.midMs) ? 3 : 1;
  }
  return ev;
}

// 按键当前状态写入 Button，并让这次按压不再产生事件（比如用来唤醒的那一下）
static void swallowPress(Button &b) {
  b.down = digitalRead(b.pin) == LOW;
  b.longFired = true;
}

// ---------------- 息屏 / 关机 ----------------
static bool screenOff = false;
static uint32_t screenOffAt = 0;

static void setScreenOff(bool off) {
  screenOff = off;
  if (off) {
    stopPriorityScan();
    screenOffAt = millis();
    netPaused = true;
    ledcWrite(0, 0);
    tft.writecommand(TFT_SLPIN);
    WiFi.setSleep(WIFI_PS_MAX_MODEM);
    setCpuFrequencyMhz(80);
  } else {
    setCpuFrequencyMhz(240);
    WiFi.setSleep(WIFI_PS_MIN_MODEM);
    tft.writecommand(TFT_SLPOUT);
    delay(120);  // ST7789 退出睡眠后要等 120ms 才能接收数据
    drawDashboard();
    setBrightness(brightnessIdx);
    netPaused = false;
  }
}

// 这块板子没有硬件电源开关，「关机」就是深度睡眠，按 KEY 唤醒后重新启动
[[noreturn]] static void enterDeepSleep() {
  pinMode(PIN_POWER_ON, OUTPUT);
  digitalWrite(PIN_POWER_ON, LOW);
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, LOW);
  // 普通 IO 睡眠时会悬空，保持低电平才能确实切断屏幕供电
  gpio_hold_en((gpio_num_t)PIN_POWER_ON);
  gpio_hold_en((gpio_num_t)PIN_BL);
  gpio_deep_sleep_hold_en();
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN_PREV, 0);
  rtc_gpio_pullup_en((gpio_num_t)PIN_BTN_PREV);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN_PREV);
  esp_deep_sleep_start();
}

[[noreturn]] static void powerOff() {
  setBrightness(brightnessIdx);
  drawMessage("Power off", "hold KEY 1s to turn on");
  delay(800);
  while (digitalRead(PIN_BTN_PREV) == LOW || digitalRead(PIN_BTN_NEXT) == LOW) delay(10);  // 没松手就睡会立刻被唤醒
  ledcWrite(0, 0);
  tft.writecommand(TFT_SLPIN);
  delay(10);
  ledcDetachPin(PIN_BL);
  enterDeepSleep();
}


// ---------------- 配置 ----------------
static String prefOr(const char *key, const char *def) {
  return prefs.isKey(key) ? prefs.getString(key, def) : String(def);
}

static void loadConfig() {
  // 单个 JSON 值保存两组凭据，避免掉电时只更新了其中一部分。
  JsonDocument wifi;
  bool loaded = !deserializeJson(wifi, prefs.getString("wifi_profiles", ""));
  JsonArray profiles = wifi.as<JsonArray>();
  loaded = loaded && profiles.size() == 2;
  for (int i = 0; loaded && i < 2; i++)
    loaded = profiles[i]["ssid"].is<String>() && profiles[i]["pass"].is<String>();
  if (loaded) {
    for (int i = 0; i < 2; i++) {
      cfgWifi[i].ssid = profiles[i]["ssid"].as<String>();
      cfgWifi[i].pass = profiles[i]["pass"].as<String>();
    }
  } else {
    // 升级前保存的单 WiFi 继续作为优先网络使用。
    cfgWifi[0] = {prefOr("wifi_ssid", WIFI_SSID), prefOr("wifi_pass", WIFI_PASSWORD)};
    cfgWifi[1] = {WIFI_SSID_2, WIFI_PASSWORD_2};
    if (cfgWifi[0].ssid == "your-wifi") cfgWifi[0] = {};
  }
  cfgUrl = prefOr("url", KOMARI_URL);
  cfgKey = prefOr("key", KOMARI_API_KEY);
  while (cfgUrl.endsWith("/")) cfgUrl.remove(cfgUrl.length() - 1);
}

// ---------------- 配网：热点 + 强制门户 ----------------
// 手机扫屏幕上的二维码连上热点，系统会自动弹出配网页面（也可以手动打开 192.168.4.1）
static WebServer web(80);
static DNSServer dns;
static String scanJson = "[]";
static String apName;
static uint32_t restartAt = 0;

static const char PORTAL_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="zh"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Komari 副屏配网</title><style>
body{margin:0;background:#111;color:#eee;font:16px -apple-system,system-ui,sans-serif}
main{max-width:420px;margin:0 auto;padding:20px 16px}
h1{font-size:20px;margin:0 0 4px}p.s{color:#888;margin:0 0 20px;font-size:14px}
label{display:block;margin:16px 0 6px;color:#aaa;font-size:14px}
select,input[type=text],input[type=password],input[type=url]{width:100%;box-sizing:border-box;padding:12px;border:1px solid #333;border-radius:8px;background:#1c1c1c;color:#eee;font-size:16px}
.row{display:flex;gap:8px}.row select{flex:1;min-width:0}
button{padding:12px 14px;border:0;border-radius:8px;background:#333;color:#eee;font-size:16px}
button.go{width:100%;margin-top:24px;background:#3a7bd5;font-weight:600}
.chk{display:flex;align-items:center;gap:6px;margin-top:8px;color:#aaa;font-size:14px}
details{margin-top:20px;border-top:1px solid #222;padding-top:12px}summary{color:#aaa}
.manual{display:none;margin-top:8px}
</style></head><body><main>
<h1>Komari 副屏配网</h1><p class="s">先连接优先网络，失败后连接备用网络。每个网络尝试约 20 秒，仅支持 2.4GHz。</p>
<form method="POST" action="/save">
<label for="s">优先 WiFi（家庭网络）</label>
<div class="row"><select id="s" name="ssid" onchange="sel(0)"><option value="">扫描中…</option></select>
<button type="button" onclick="scan(1)">刷新</button></div>
<input type="text" class="manual" id="m" name="manual" placeholder="手动输入优先 WiFi 名称">
<label for="p">优先 WiFi 密码</label>
<input type="password" id="p" name="pass" autocomplete="off">
<div class="chk"><input type="checkbox" id="sp" onclick="document.getElementById('p').type=this.checked?'text':'password'"><label for="sp" style="margin:0">显示密码</label></div>
<div class="chk"><input type="checkbox" name="open" id="open" value="1"><label for="open" style="margin:0">开放网络（清除该网络密码）</label></div>
<label for="s2">热点（可留空）</label>
<select id="s2" name="ssid2" onchange="sel(1)"><option value="">扫描中…</option></select>
<input type="text" class="manual" id="m2" name="manual2" placeholder="手动输入手机热点名称">
<label for="p2">备用 WiFi 密码</label>
<input type="password" id="p2" name="pass2" autocomplete="off">
<div class="chk"><input type="checkbox" id="sp2" onclick="document.getElementById('p2').type=this.checked?'text':'password'"><label for="sp2" style="margin:0">显示密码</label></div>
<div class="chk"><input type="checkbox" name="open2" id="open2" value="1"><label for="open2" style="margin:0">开放网络（清除该网络密码）</label></div>
<details id="k"><summary>Komari 面板设置</summary>
<label>面板地址</label><input type="url" name="url" id="u" placeholder="https://status.example.com">
<label>API Key</label><input type="password" name="key" id="key" autocomplete="off">
<div class="chk"><input type="checkbox" name="clearkey" id="ck" value="1"><label for="ck" style="margin:0">清除已保存的 API Key</label></div>
</details>
<button class="go">保存并重启</button>
</form></main><script>
const C=%CFG%;
const slots=[['s','m','p'],['s2','m2','p2']].map(ids=>ids.map(id=>document.getElementById(id)));
document.getElementById('u').value=C.url;
document.getElementById('key').placeholder=C.hasKey?'已保存，留空则不修改':'公开站点可留空';
if(!C.url)document.getElementById('k').open=true;
function bars(r){return r>-55?'▂▄▆█':r>-67?'▂▄▆':r>-78?'▂▄':'▂'}
function sel(i){
  const [s,m,p]=slots[i],manual=s.value==='__manual__';
  m.style.display=manual?'block':'none';
  const ssid=manual?m.value:s.value;
  p.placeholder=C.wifi.some(n=>n.ssid===ssid&&n.hasPass)?'已保存，留空则不修改':'';
}
slots.forEach((slot,i)=>slot[1].addEventListener('input',()=>sel(i)));
function fillSlot(i,list,current){
  const [s,m]=slots[i];s.innerHTML='';
  if(i===1){const o=document.createElement('option');o.value='';o.textContent='不使用热点';s.appendChild(o)}
  let hit=false;
  for(const n of list){
    const o=document.createElement('option');o.value=n.s;
    o.textContent=n.s+'  '+bars(n.r)+(n.l?'  🔒':'');
    if(n.s===current){o.selected=true;hit=true}s.appendChild(o);
  }
  const o=document.createElement('option');o.value='__manual__';o.textContent='其他网络（手动输入）…';s.appendChild(o);
  if(!hit&&current){o.selected=true;m.value=current}
  else if(!current&&i===1)s.value='';
  else if(!list.length)o.selected=true;
  sel(i);
}
function scan(refresh){
  // 刷新扫描列表时保留用户尚未保存的选择。
  const current=slots.map(([s,m],i)=>refresh?(s.value==='__manual__'?m.value:s.value):C.wifi[i].ssid);
  fetch('/scan'+(refresh?'?refresh=1':'')).then(x=>x.json()).then(list=>slots.forEach((_,i)=>fillSlot(i,list,current[i])))
    .catch(()=>slots.forEach((_,i)=>fillSlot(i,[],current[i])));
}
scan(false);
</script></body></html>)HTML";

static void scanWifi() {
  int n = WiFi.scanNetworks();
  std::vector<int> best;  // 同名 WiFi 只保留信号最强的
  for (int i = 0; i < n; i++) {
    if (WiFi.SSID(i).isEmpty()) continue;
    bool dup = false;
    for (int &j : best) {
      if (WiFi.SSID(j) != WiFi.SSID(i)) continue;
      dup = true;
      if (WiFi.RSSI(i) > WiFi.RSSI(j)) j = i;
    }
    if (!dup) best.push_back(i);
  }
  std::sort(best.begin(), best.end(), [](int a, int b) { return WiFi.RSSI(a) > WiFi.RSSI(b); });
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i : best) {
    JsonObject o = arr.add<JsonObject>();
    o["s"] = WiFi.SSID(i);
    o["r"] = WiFi.RSSI(i);
    o["l"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  scanJson = "";
  serializeJson(doc, scanJson);
  WiFi.scanDelete();
}

static String htmlEscape(const String &in) {
  String out;
  for (char c : in) {
    if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '&') out += "&amp;";
    else out += c;
  }
  return out;
}

static void sendPage(const String &title, const String &msg) {
  web.send(200, "text/html; charset=utf-8",
           "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
           "<style>body{background:#111;color:#eee;font:16px system-ui,sans-serif;padding:32px 16px;text-align:center}a{color:#6af}</style></head><body><h2>" +
               title + "</h2><p>" + msg + "</p></body></html>");
}

static void handleRoot() {
  JsonDocument cfg;
  JsonArray wifi = cfg["wifi"].to<JsonArray>();
  for (const WifiProfile &profile : cfgWifi) {
    JsonObject entry = wifi.add<JsonObject>();
    entry["ssid"] = profile.ssid;
    entry["hasPass"] = !profile.pass.isEmpty();
  }
  cfg["url"] = cfgUrl;
  cfg["hasKey"] = cfgKey.length() > 0;
  String json;
  serializeJson(cfg, json);
  json.replace("<", "\\u003c");  // 防止 </script> 截断
  String page = FPSTR(PORTAL_HTML);
  page.replace("%CFG%", json);
  web.send(200, "text/html; charset=utf-8", page);
}

static void handleSave() {
  WifiProfile updated[2];
  for (int i = 0; i < 2; i++) {
    String suffix = i ? "2" : "";
    // 兼容升级前已打开的配网页面，缺少第二组字段时保留备用配置。
    if (i == 1 && !web.hasArg("ssid2")) {
      updated[i] = cfgWifi[i];
      continue;
    }
    String ssid = web.arg("ssid" + suffix);
    if (ssid == "__manual__") ssid = web.arg("manual" + suffix);
    String pass = web.arg("pass" + suffix);
    if (ssid.isEmpty()) {
      updated[i] = {};
      continue;
    }
    if (ssid.length() > 32 || pass.length() > 64)
      return sendPage("WiFi 名称或密码过长", "<a href='/'>返回</a>");
    if (web.arg("open" + suffix) == "1") pass = "";
    else if (pass.isEmpty()) {
      for (const WifiProfile &saved : cfgWifi)
        if (saved.ssid == ssid) { pass = saved.pass; break; }
    }
    updated[i] = {ssid, pass};
  }
  String url = web.arg("url");
  url.trim();
  while (url.endsWith("/")) url.remove(url.length() - 1);
  String key = web.arg("key");
  key.trim();

  if (updated[0].ssid.isEmpty()) return sendPage("请选择优先 WiFi", "<a href='/'>返回</a>");
  if (url.length() && !url.startsWith("http://") && !url.startsWith("https://"))
    return sendPage("面板地址需要以 http:// 或 https:// 开头", "<a href='/'>返回</a>");
  if (!updated[1].ssid.isEmpty() && updated[0].ssid == updated[1].ssid)
    return sendPage("两个 WiFi 名称不能相同", "<a href='/'>返回</a>");
  JsonDocument wifi;
  JsonArray profiles = wifi.to<JsonArray>();
  for (const WifiProfile &profile : updated) {
    JsonObject entry = profiles.add<JsonObject>();
    entry["ssid"] = profile.ssid;
    entry["pass"] = profile.pass;
  }
  String json;
  serializeJson(wifi, json);
  if (prefs.putString("wifi_profiles", json) == 0) {
    web.send(500, "text/plain; charset=utf-8", "保存 WiFi 失败，请重试");
    return;
  }
  if (url.length()) prefs.putString("url", url);
  if (web.arg("clearkey") == "1") prefs.putString("key", "");
  else if (key.length()) prefs.putString("key", key);

  sendPage("已保存", "设备正在重启并连接 <b>" + htmlEscape(updated[0].ssid) + "</b>，可以关闭此页面。");
  restartAt = millis() + 1500;
}

// ---- 二维码 ----
static uint8_t qrModules[57 * 57];  // 最大支持版本 10
static int qrSize = 0;

static void qrCapture(esp_qrcode_handle_t q) {
  qrSize = esp_qrcode_get_size(q);
  for (int y = 0; y < qrSize; y++)
    for (int x = 0; x < qrSize; x++) qrModules[y * qrSize + x] = esp_qrcode_get_module(q, x, y);
}

static void drawQr(int x, int y, int maxPx) {
  if (!qrSize) return;
  const int quiet = 2;
  int px = maxPx / (qrSize + 2 * quiet);
  int total = px * (qrSize + 2 * quiet);
  spr.fillRect(x, y, total, total, TFT_WHITE);
  for (int my = 0; my < qrSize; my++)
    for (int mx = 0; mx < qrSize; mx++)
      if (qrModules[my * qrSize + mx]) spr.fillRect(x + (mx + quiet) * px, y + (my + quiet) * px, px, px, TFT_BLACK);
}

static void drawPortal(const String &reason) {
  spr.fillSprite(C_BG);
  drawQr(8, 8, 154);
  const int x = 172;
  text("WiFi Setup", x, 6, C_FG);
  spr.setViewport(x, 28, W - x - 6, 18);
  text(reason, 0, 0, C_WARN, TL_DATUM, F_SMALL);
  spr.resetViewport();
  text("1. Scan QR to join", x, 52, C_DIM, TL_DATUM, F_SMALL);
  text(apName, x, 68, C_FG);
  text("2. Open in browser", x, 94, C_DIM, TL_DATUM, F_SMALL);
  text("192.168.4.1", x, 110, C_FG);
  int clients = WiFi.softAPgetStationNum();
  if (clients > 0) {
    spr.fillRect(x, 145, 7, 7, C_OK);
    text("phone connected", x + 12, 139, C_OK, TL_DATUM, F_SMALL);
  } else if (cfgWifi[0].ssid.length()) {
    text("KEY: retry WiFi", x, 139, C_DIM, TL_DATUM, F_SMALL);
  }
  spr.pushSprite(0, 0);
}

// 进入后不再返回：保存配置、按 KEY 或超时后重启
[[noreturn]] static void runPortal(const String &reason) {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char name[24];
  snprintf(name, sizeof name, "Komari-Setup-%02X%02X", mac[4], mac[5]);
  apName = name;

  drawMessage("WiFi Setup", "scanning networks...");
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP_STA);
  scanWifi();
  WiFi.softAP(apName.c_str());
  delay(100);
  dns.start(53, "*", WiFi.softAPIP());

  String wifiQr = "WIFI:T:nopass;S:" + apName + ";;";
  esp_qrcode_config_t qcfg = {qrCapture, 10, ESP_QRCODE_ECC_MED};
  esp_qrcode_generate(&qcfg, wifiQr.c_str());

  web.on("/", HTTP_GET, handleRoot);
  web.on("/save", HTTP_POST, handleSave);
  web.on("/scan", HTTP_GET, [] {
    if (web.hasArg("refresh")) scanWifi();
    web.send(200, "application/json", scanJson);
  });
  // 其余请求（包括手机系统的联网检测）一律跳到配网页，触发自动弹窗
  web.onNotFound([] {
    web.sendHeader("Location", "http://192.168.4.1/", true);
    web.send(302, "text/plain", "");
  });
  web.begin();

  uint32_t lastDraw = 0, lastClient = millis();
  for (;;) {
    dns.processNextRequest();
    web.handleClient();
    if (WiFi.softAPgetStationNum() > 0) lastClient = millis();
    // 已配置过 WiFi（比如路由器临时断电）时，5 分钟没人连热点就重启重试
    if (cfgWifi[0].ssid.length() && millis() - lastClient > 5 * 60 * 1000) ESP.restart();
    if (restartAt && millis() > restartAt) ESP.restart();
    int ep = pollButton(btnPrev);
    if (ep == 1 && cfgWifi[0].ssid.length()) ESP.restart();
    if (ep == 2) powerOff();
    pollButton(btnNext);
    if (millis() - lastDraw > 500) {
      lastDraw = millis();
      drawPortal(reason);
    }
    delay(2);
  }
}

// 只由主循环管理连接与后台扫描；息屏期间暂停优先网络检查。
static const uint32_t PRIORITY_CHECK_MS = 5 * 60 * 1000UL;
static int wifiAttempt = -1;
static uint32_t wifiAttemptAt = 0;
static uint32_t priorityCheckAt = 0;
static bool priorityScanRunning = false;

// Arduino 2.0.17 的 scanNetworks 未清零 wifi_scan_config_t，并用驻留时间推算超时。
// 显式初始化后台扫描参数，沿用 Arduino 的事件/结果缓存，避免与其扫描完成处理争用。
class PriorityWifiScan : public WiFiScanClass, public WiFiGenericClass {
 public:
  static int start() {
    if (getStatusBits() & WIFI_SCANNING_BIT) return WIFI_SCAN_FAILED;
    WiFi.scanDelete();
    wifi_scan_config_t config = {};
    config.show_hidden = true;
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min = 40;
    config.scan_time.active.max = 80;
    config.home_chan_dwell_time = 30;
    _scanAsync = true;
    _scanTimeout = 15000;
    _scanStarted = millis();
    if (!_scanStarted) ++_scanStarted;
    clearStatusBits(WIFI_SCAN_DONE_BIT);
    setStatusBits(WIFI_SCANNING_BIT);
    esp_err_t err = esp_wifi_scan_start(&config, false);
    if (err == ESP_OK) return WIFI_SCAN_RUNNING;
    clearStatusBits(WIFI_SCANNING_BIT);
    _scanStarted = 0;
    return WIFI_SCAN_FAILED;
  }
  static void cancel() {
    esp_wifi_scan_stop();
    clearStatusBits(WIFI_SCANNING_BIT | WIFI_SCAN_DONE_BIT);
    _scanStarted = 0;
    WiFi.scanDelete();
  }
};

static void stopPriorityScan() {
  if (!priorityScanRunning) return;
  PriorityWifiScan::cancel();
  priorityScanRunning = false;
  priorityCheckAt = millis();
}

static void beginWifiAttempt() {
  stopPriorityScan();
  WiFi.disconnect();
  WiFi.begin(cfgWifi[wifiAttempt].ssid.c_str(), cfgWifi[wifiAttempt].pass.c_str());
  wifiAttemptAt = millis();
}

static void checkPriorityWifi() {
  if (!priorityScanRunning) {
    if (millis() - priorityCheckAt < PRIORITY_CHECK_MS) return;
    priorityCheckAt = millis();
    // 异步扫描所有信道并匹配家庭 SSID，不主动断开当前热点连接。
    int result = PriorityWifiScan::start();
    priorityScanRunning = result != WIFI_SCAN_FAILED;
    return;
  }
  int count = WiFi.scanComplete();
  if (count == WIFI_SCAN_RUNNING) return;
  if (count == WIFI_SCAN_FAILED) {
    stopPriorityScan();
    return;
  }
  bool found = false;
  for (int i = 0; i < count; i++)
    if (WiFi.SSID(i) == cfgWifi[0].ssid) found = true;
  WiFi.scanDelete();
  priorityScanRunning = false;
  priorityCheckAt = millis();
  if (found) {
    wifiAttempt = 0;
    beginWifiAttempt();
  }
}

static bool maintainWifi() {
  // 切换后可能短暂收到旧连接状态，只有目标 SSID 连上才结束本次尝试。
  if (WiFi.status() == WL_CONNECTED &&
      (wifiAttempt < 0 || WiFi.SSID() == cfgWifi[wifiAttempt].ssid)) {
    if (wifiAttempt >= 0) priorityCheckAt = millis();
    wifiAttempt = -1;
    if (WiFi.SSID() == cfgWifi[0].ssid) {
      stopPriorityScan();
      priorityCheckAt = millis();
    } else {
      checkPriorityWifi();
    }
    return true;
  }
  stopPriorityScan();
  if (wifiAttempt >= 0 && millis() - wifiAttemptAt < 20000) return true;
  ++wifiAttempt;
  while (wifiAttempt < 2 && cfgWifi[wifiAttempt].ssid.isEmpty()) ++wifiAttempt;
  if (wifiAttempt == 2) return false;
  beginWifiAttempt();
  return true;
}

// ---------------- 入口 ----------------
void setup() {
  bool wokeByKey = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;
  if (wokeByKey) {
    // 要按住约 1 秒才开机，防止放在包里被误触后耗电
    rtc_gpio_deinit((gpio_num_t)PIN_BTN_PREV);
    pinMode(PIN_BTN_PREV, INPUT_PULLUP);
    uint32_t t = millis();
    while (digitalRead(PIN_BTN_PREV) == LOW && millis() - t < 800) delay(10);
    if (digitalRead(PIN_BTN_PREV) == HIGH) enterDeepSleep();
  }
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PIN_POWER_ON);
  gpio_hold_dis((gpio_num_t)PIN_BL);

  pinMode(PIN_POWER_ON, OUTPUT);
  digitalWrite(PIN_POWER_ON, HIGH);
  pinMode(PIN_BTN_PREV, INPUT_PULLUP);
  pinMode(PIN_BTN_NEXT, INPUT_PULLUP);
  if (wokeByKey) swallowPress(btnPrev);  // 开机那一下不算操作
  Serial.begin(115200);

  prefs.begin("komari", false);
  savedUuid = prefs.getString("uuid", "");

  tft.init();
  tft.setRotation(SCREEN_ROTATION);
  tft.fillScreen(C_BG);
  ledcSetup(0, 5000, 8);
  ledcAttachPin(PIN_BL, 0);
  setBrightness(prefs.getUChar("bl", 0));

  spr.setColorDepth(16);
  if (!spr.createSprite(W, H)) {
    spr.setColorDepth(8);
    spr.createSprite(W, H);
  }
  spr.setTextWrap(false, false);  // 抗锯齿字体默认超宽自动换行，会让滚动文字折成两行

  dataMutex = xSemaphoreCreateMutex();
  tlsClient.setInsecure();  // 不校验证书；只读监控数据，够用

  loadConfig();
  if (prefs.getBool("portal", false)) {  // 运行中长按 BOOT 3 秒触发
    prefs.putBool("portal", false);
    runPortal("Setup requested");
  }
  if (cfgWifi[0].ssid.isEmpty()) runPortal("No WiFi configured");

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);  // 由顺序连接逻辑统一重试。
  uint32_t held = 0;
  while (WiFi.status() != WL_CONNECTED) {
    if (!maintainWifi()) runPortal("Can't connect saved WiFi");
    if (wifiAttempt >= 0 && wifiAttempt < 2)
      drawMessage("WiFi", "connecting " + cfgWifi[wifiAttempt].ssid);
    if (digitalRead(PIN_BTN_NEXT) == LOW) {
      if (!held) held = millis();
      if (millis() - held > 3000) runPortal("Setup requested");
    } else held = 0;
    delay(100);
  }
  configTzTime(TIMEZONE, "ntp.aliyun.com", "pool.ntp.org", "time.cloudflare.com");
  drawMessage("Komari", WiFi.localIP().toString());

  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
  bool keyDown = digitalRead(PIN_BTN_PREV) == LOW, bootDown = digitalRead(PIN_BTN_NEXT) == LOW;

  if (screenOff) {
    static bool released = false;  // 按键组合松开后才接受唤醒
    if (millis() - screenOffAt < 300) released = false;
    if (!keyDown && !bootDown) released = true;
    if (released && (keyDown || bootDown)) {
      swallowPress(btnPrev);
      swallowPress(btnNext);
      setScreenOff(false);
    } else if (SCREEN_OFF_POWER_DOWN_MIN > 0 && millis() - screenOffAt > SCREEN_OFF_POWER_DOWN_MIN * 60000UL) {
      ledcDetachPin(PIN_BL);  // 屏幕已经睡了，不再提示，直接关机
      enterDeepSleep();
    }
    delay(20);
    return;
  }

  int ep = pollButton(btnPrev);
  int en = pollButton(btnNext);

  // 同时按下两个键：息屏
  static uint32_t bothSince = 0;
  if (keyDown && bootDown) {
    if (!bothSince) bothSince = millis();
    if (millis() - bothSince > 80) {
      bothSince = 0;
      swallowPress(btnPrev);
      swallowPress(btnNext);
      setScreenOff(true);
      return;
    }
  } else {
    bothSince = 0;
  }

  if (ep == 1) switchNode(-1);
  if (en == 1) switchNode(+1);
  if (en == 2) {  // 长按 BOOT 3 秒：重启进入配网
    prefs.putBool("portal", true);
    drawMessage("WiFi Setup", "restarting...");
    delay(300);
    ESP.restart();
  }
  if (ep == 2) powerOff();  // 长按 KEY 3 秒
  if (ep == 3) {  // 按住 KEY 0.7 秒再松开：切换亮度
    setBrightness(brightnessIdx + 1);
    prefs.putUChar("bl", brightnessIdx);
  }

  if (!maintainWifi()) {
    // 两组网络都失败后重启进入配网，避免与仍在运行的 RPC 线程争用 WiFi。
    prefs.putBool("portal", true);
    ESP.restart();
  }

  static uint32_t lastFrame = 0;
  if (millis() - lastFrame >= 33) {  // ~30fps，CPU 型号滚动够顺滑
    lastFrame = millis();
    drawDashboard();
  }
  delay(5);
}
