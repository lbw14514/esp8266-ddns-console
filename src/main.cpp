#include <Arduino.h>
#include <EEPROM.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <stddef.h>
#include <cstdint>
#include <cstring>
#include "app_context.h"
#include "web_ui.h"

namespace {

constexpr uint32_t CONFIG_MAGIC = 0x4553503C;  // 配置版本标记 ASCII 为 ESP< 结构体布局变动时必须换值
constexpr size_t EEPROM_SIZE = 4096;  // ESP8266 EEPROM 模拟区固定占一个 flash 扇区 4KB
constexpr uint32_t WIFI_ATTEMPT_DELAY_MS = 800;  // 估算 等当前 HTTP 响应发完再切信道 见 TECHNICAL 非阻塞连接
constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 15000;  // 估算 掉线后每 15 秒重连一次
constexpr uint32_t PORTAL_FALLBACK_DELAY_MS = 5000;  // 估算 重连 5 秒仍未成功就开配网 AP
constexpr uint32_t PORTAL_HOLD_MS = 600000;  // 估算 待测 配网 AP 至少保持 10 分钟 让用户能改完再保存
constexpr uint32_t RESTART_DELAY_MS = 900;  // 估算 留时间让浏览器收到保存成功的响应再重启
constexpr size_t AP_PASSWORD_MIN_LENGTH = 8;  // WPA2 密码最短 8 位 协议规定
constexpr size_t STREAM_CHUNK_SIZE = 448;  // 实测 整页约 24KB 分块发送 峰值从约 25KB 降到约 1KB
constexpr size_t STREAM_LOOKAHEAD_SIZE = 32;  // 占位符最长约 17 字节 32 是覆盖跨块占位符的余量
constexpr size_t MAX_PAGE_TOKENS = 48;  // 仪表盘实际替换项约 40 个 留余量
constexpr size_t MAX_SCAN_RESULTS = 24;  // 页面最多展示 24 个去重后的 SSID
constexpr uint16_t DEFAULT_WEB_PORT = 80;  // HTTP 默认端口 见 README 出厂默认值
constexpr uint32_t DEFAULT_DDNS_INTERVAL_SEC = 600;  // README 出厂默认 10 分钟检查一次
constexpr uint32_t DEFAULT_DDNS_RETRY_SEC = 60;  // README 出厂默认 失败后 1 分钟重试
constexpr uint32_t DEFAULT_DDNS_FORCE_SEC = 86400;  // README 出厂默认 24 小时至少更新一次
constexpr uint32_t DDNS_INTERVAL_MIN_SEC = 10;  // 页面校验下限 与 README 允许范围表一致
constexpr uint32_t DDNS_INTERVAL_MAX_SEC = 604800;  // 页面校验上限 7 天
constexpr uint32_t DDNS_RETRY_MIN_SEC = 10;  // 同上 重试间隔下限
constexpr uint32_t DDNS_RETRY_MAX_SEC = 3600;  // 同上 重试间隔上限
constexpr uint32_t DDNS_FORCE_MIN_SEC = 600;  // 同上 强制更新下限
constexpr uint32_t DDNS_FORCE_MAX_SEC = 2592000;  // 同上 强制更新上限 30 天
constexpr uint16_t SETUP_AP_CHANNEL_DELAY_MS = 300;  // 估算 AP 切换信道后等客户端重连
constexpr char CLEAR_SECRET_VALUE[] = "-";
constexpr char SETUP_AP_SSID[] = "ESP8266-Setup";
constexpr char DDNS_GET[] = "GET";
constexpr char DDNS_POST[] = "POST";
const char ALIYUN_RR_DEFAULT[] = "@";
const char* const DDNS_PROVIDERS[] = {"generic", "aliyun", "cloudflare", "dnspod"};
const char* const DDNS_RECORD_TYPES[] = {"A", "AAAA", "CNAME"};
const char* const NTP_SERVERS[] = {"pool.ntp.org", "time.nist.gov"};

}

// 连接任务状态 仅在 main.cpp 内使用
enum class ConnectJob : uint8_t { None, Probe, Save };

struct ConnectAttempt {
  ConnectJob job = ConnectJob::None;
  uint32_t startAt = 0;
  uint32_t startedAt = 0;
  uint32_t restartAt = 0;
  bool active = false;
  bool started = false;
  bool resultReady = false;
  bool succeeded = false;
  bool dhcpAddresses = false;
};

DeviceConfig config{};  // EEPROM 载入后的完整配置 运行期唯一权威副本
String currentDdnsIp;  // 本轮探测到的公网 IP 页面与 DDNS 共用
String lastDdnsIp;  // 上一次写入 DDNS 成功的公网 IP
uint32_t lastDdnsSync = 0;  // 上次成功写入的 millis
uint32_t nextDdnsAttempt = 0;  // 下次 DDNS 尝试的 millis

namespace {

DeviceConfig* stagingConfig = nullptr;  // 待保存配置副本 只在连接任务期间存在

DeviceConfig& staging() {
  if (stagingConfig == nullptr) {
    stagingConfig = new DeviceConfig(config);
  }
  return *stagingConfig;
}

void releaseStaging() {
  delete stagingConfig;
  stagingConfig = nullptr;
}

ConnectAttempt connectAttempt;
ESP8266WebServer dashboardServer(DEFAULT_WEB_PORT);
ESP8266WebServer apServer(DEFAULT_WEB_PORT);
bool setupPortalActive = false;
bool serverStarted = false;
bool apRoutesReady = false;
bool dashboardRoutesReady = false;
uint32_t lastReconnectMs = 0;  // 上次发起 WiFi 重连的时刻 重连间隔 15 秒的计时基准
uint32_t portalFallbackAt = PORTAL_FALLBACK_DELAY_MS;  // 该开配网 AP 的 millis 每次重连后顺延 5 秒
uint32_t portalHoldUntil = 0;
}

bool copyText(char* target, size_t targetSize, const String& value) {
  bool fits = value.length() + 1 <= targetSize;
  if (!fits) {
    Serial.printf("字段超长已截断: %u -> %u\n",
                  static_cast<unsigned>(value.length()),
                  static_cast<unsigned>(targetSize - 1));
  }
  value.toCharArray(target, targetSize);
  return fits;
}

// Arduino 核心没有公开 crc32 接口 自写一份标准 crc32 多项式 0xEDB88320
uint32_t crc32Of(const uint8_t* data, size_t length) {
  uint32_t crc = 0xFFFFFFFF;
  for (size_t index = 0; index < length; index++) {
    crc ^= data[index];
    for (uint8_t bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
    }
  }
  return ~crc;
}

uint32_t configChecksum() {
  return crc32Of(reinterpret_cast<const uint8_t*>(&config), offsetof(DeviceConfig, crc));
}

namespace {

void applySecretValue(char* field, size_t size, const String& submitted) {
  String value = submitted;
  value.trim();
  if (value.length() == 0) {
    return;
  }
  if (value == CLEAR_SECRET_VALUE) {
    copyText(field, size, "");
    return;
  }
  copyText(field, size, value);
}

bool isAllowedValue(const char* value, const char* const* allowed, size_t count) {
  for (size_t index = 0; index < count; index++) {
    if (strcmp(value, allowed[index]) == 0) {
      return true;
    }
  }
  return false;
}

void normalizeProvider(char* provider, size_t size) {
  if (!isAllowedValue(provider, DDNS_PROVIDERS, sizeof(DDNS_PROVIDERS) / sizeof(DDNS_PROVIDERS[0]))) {
    copyText(provider, size, DDNS_PROVIDERS[0]);
  }
}

void normalizeRecordType(char* recordType, size_t size) {
  if (!isAllowedValue(recordType, DDNS_RECORD_TYPES, sizeof(DDNS_RECORD_TYPES) / sizeof(DDNS_RECORD_TYPES[0]))) {
    copyText(recordType, size, CALLBACK_RECORD_TYPE);
  }
}

bool parsePort(const String& text, uint16_t& port) {
  String value = text;
  value.trim();
  if (value.length() == 0) {
    return false;
  }
  for (size_t index = 0; index < value.length(); index++) {
    if (!isDigit(value[index])) {
      return false;
    }
  }
  long parsed = value.toInt();
  if (parsed < 1 || parsed > 65535) {
    return false;
  }
  port = static_cast<uint16_t>(parsed);
  return true;
}

void startClock() {
  configTime(0, 0, NTP_SERVERS[0], NTP_SERVERS[1]);
}

void setDefaults() {
  memset(&config, 0, sizeof(config));
  config.magic = CONFIG_MAGIC;
  copyText(config.staticIp, sizeof(config.staticIp), "192.168.1.50");
  copyText(config.gateway, sizeof(config.gateway), "192.168.1.1");
  copyText(config.subnet, sizeof(config.subnet), "255.255.255.0");
  copyText(config.dns, sizeof(config.dns), "8.8.8.8");
  copyText(config.ddnsProvider, sizeof(config.ddnsProvider), "generic");
  copyText(config.aliyunRR, sizeof(config.aliyunRR), "@");
  copyText(config.aliyunType, sizeof(config.aliyunType), "A");
  copyText(config.tencentRecordType, sizeof(config.tencentRecordType), "A");
  copyText(config.ddnsIpUrl, sizeof(config.ddnsIpUrl), DEFAULT_PUBLIC_IP_APIS[0]);
  copyText(config.ddnsMethod, sizeof(config.ddnsMethod), DDNS_GET);
  config.ddnsIntervalSec = DEFAULT_DDNS_INTERVAL_SEC;
  config.ddnsRetrySec = DEFAULT_DDNS_RETRY_SEC;
  config.ddnsForceSec = DEFAULT_DDNS_FORCE_SEC;
  config.webPort = DEFAULT_WEB_PORT;
  config.tlsInsecure = 0;
}

bool configRangeValid() {
  return config.ddnsIntervalSec >= DDNS_INTERVAL_MIN_SEC && config.ddnsIntervalSec <= DDNS_INTERVAL_MAX_SEC &&
         config.ddnsRetrySec >= DDNS_RETRY_MIN_SEC && config.ddnsRetrySec <= DDNS_RETRY_MAX_SEC &&
         config.ddnsForceSec >= DDNS_FORCE_MIN_SEC && config.ddnsForceSec <= DDNS_FORCE_MAX_SEC &&
         config.webPort != 0;
}

bool loadConfig() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, config);
  if (config.magic != CONFIG_MAGIC || config.crc != configChecksum() || !configRangeValid()) {
    Serial.println("配置无效或已损坏，恢复默认值");
    setDefaults();
    saveConfig();
    return false;
  }
  normalizeProvider(config.ddnsProvider, sizeof(config.ddnsProvider));
  normalizeRecordType(config.aliyunType, sizeof(config.aliyunType));
  normalizeRecordType(config.tencentRecordType, sizeof(config.tencentRecordType));
  if (strcasecmp(config.ddnsMethod, DDNS_POST) != 0) {
    copyText(config.ddnsMethod, sizeof(config.ddnsMethod), DDNS_GET);
  }
  return true;
}

bool isIpv4Text(const String& text) {
  String value = text;
  value.trim();
  IPAddress parsed;
  return value.length() > 0 && parsed.fromString(value);
}

String htmlEscape(const String& value) {
  String escaped;
  escaped.reserve(value.length() + 16);
  for (size_t index = 0; index < value.length(); index++) {
    switch (value[index]) {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += value[index];
    }
  }
  return escaped;
}

void redirectToRoot(ESP8266WebServer& target) {
  target.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
  target.sendHeader("Cache-Control", "no-store");
  target.send(302, "text/plain", "");
}

void sendJson(ESP8266WebServer& target, int code, const String& body) {
  target.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  target.send(code, "application/json", body);
}

String escapeJson(const String& value);

void appendNetworkAddresses(String& json) {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  json += ",\"ssid\":\"" + escapeJson(WiFi.SSID()) + "\"";
  json += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
  json += ",\"gateway\":\"" + WiFi.gatewayIP().toString() + "\"";
  json += ",\"subnet\":\"" + WiFi.subnetMask().toString() + "\"";
  json += ",\"dns\":\"" + WiFi.dnsIP().toString() + "\"";
  json += ",\"rssi\":" + String(WiFi.RSSI());
}

String currentNetworkJson(bool ok) {
  String json = "{\"ok\":";
  json += ok ? "true" : "false";
  if (ok) {
    appendNetworkAddresses(json);
  }
  json += "}";
  return json;
}

void applyDhcpAddresses() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  IPAddress ip = WiFi.localIP();
  if (static_cast<uint32_t>(ip) != 0) {
    copyText(config.staticIp, sizeof(config.staticIp), ip.toString());
  }
  IPAddress gateway = WiFi.gatewayIP();
  if (static_cast<uint32_t>(gateway) != 0) {
    copyText(config.gateway, sizeof(config.gateway), gateway.toString());
  }
  IPAddress subnet = WiFi.subnetMask();
  if (static_cast<uint32_t>(subnet) != 0) {
    copyText(config.subnet, sizeof(config.subnet), subnet.toString());
  }
  IPAddress dns = WiFi.dnsIP();
  if (static_cast<uint32_t>(dns) != 0) {
    copyText(config.dns, sizeof(config.dns), dns.toString());
  }
}

String messageBlock(const String& message, const char* kind = "") {
  if (message.length() == 0) {
    return "";
  }
  return "<div class=\"alert " + String(kind) + "\">" + htmlEscape(message) + "</div>";
}

struct PageToken {
  const char* key;
  String value;
};

struct TokenCollector {
  PageToken* tokens;
  size_t count;
  size_t capacity;
};

void replaceAll(TokenCollector& collector, const char* key, const String& value) {
  if (collector.count >= collector.capacity) {
    Serial.printf("页面占位符超出容量，已忽略: %s\n", key);
    return;
  }
  collector.tokens[collector.count].key = key;
  collector.tokens[collector.count].value = value;
  collector.count++;
}

size_t matchingTokenLength(const char* text, size_t length, const PageToken* tokens, size_t count) {
  for (size_t index = 0; index < count; index++) {
    size_t keyLength = strlen(tokens[index].key);
    if (length >= keyLength && memcmp(tokens[index].key, text, keyLength) == 0) {
      return keyLength;
    }
  }
  return 0;
}

const char PAGE_HEAD[] PROGMEM = "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>ESP8266 Core</title><style>";
const char PAGE_STYLE_END[] PROGMEM = "</style><script>";
const char PAGE_BODY_OPEN[] PROGMEM = "</script></head><body>";
const char PAGE_END[] PROGMEM = "</body></html>";
const char BUSY_PAGE[] PROGMEM = "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>ESP8266 Core</title></head><body style=\"margin:0;padding:24px;background:#0c1118;color:#e7edf5;font:15px/1.7 Arial,'Microsoft YaHei',sans-serif\"><h1 style=\"font-size:18px;margin:0 0 8px\">__TITLE__</h1><p style=\"color:#9fb0c4;margin:0\">__BODY__</p></body></html>";

size_t streamSection(ESP8266WebServer* target, const char* section, const PageToken* tokens, size_t count) {
  size_t total = strlen_P(reinterpret_cast<PGM_P>(section));
  if (count == 0) {
    if (target != nullptr) {
      target->sendContent_P(section);
    }
    return total;
  }
  const size_t chunkSize = STREAM_CHUNK_SIZE;
  const size_t lookSize = STREAM_LOOKAHEAD_SIZE;
  char buffer[STREAM_CHUNK_SIZE + STREAM_LOOKAHEAD_SIZE];
  size_t position = 0;
  size_t written = 0;
  while (position < total) {
    size_t want = total - position;
    if (want > chunkSize) {
      want = chunkSize;
    }
    size_t look = total - position - want;
    if (look > lookSize) {
      look = lookSize;
    }
    size_t available = want + look;
    memcpy_P(buffer, section + position, available);
    size_t cut = want;
    size_t windowStart = want > lookSize ? want - lookSize : 0;
    for (size_t index = want; index-- > windowStart;) {
      if (buffer[index] == '_' && buffer[index + 1] == '_') {
        if (index > 0) {
          size_t keyLength = matchingTokenLength(buffer + index, available - index, tokens, count);
          if (keyLength > 0 && index + keyLength > want) {
            cut = index;
          }
        }
        break;
      }
    }
    String chunk;
    chunk.reserve(cut + 1);
    chunk.concat(buffer, static_cast<unsigned int>(cut));
    for (size_t index = 0; index < count; index++) {
      if (chunk.indexOf(tokens[index].key) >= 0) {
        chunk.replace(tokens[index].key, tokens[index].value);
      }
    }
    if (target != nullptr) {
      target->sendContent(chunk);
    }
    written += chunk.length();
    position += cut;
  }
  return written;
}

size_t measurePage(const char* body, const PageToken* tokens, size_t count) {
  size_t length = strlen_P(reinterpret_cast<PGM_P>(PAGE_HEAD));
  length += strlen_P(reinterpret_cast<PGM_P>(WEB_STYLE));
  length += strlen_P(reinterpret_cast<PGM_P>(PAGE_STYLE_END));
  length += strlen_P(reinterpret_cast<PGM_P>(WEB_SCRIPT));
  length += strlen_P(reinterpret_cast<PGM_P>(PAGE_BODY_OPEN));
  length += streamSection(nullptr, body, tokens, count);
  length += strlen_P(reinterpret_cast<PGM_P>(PAGE_END));
  return length;
}

void sendHtmlPage(ESP8266WebServer& target, int code, const char* body, const PageToken* tokens, size_t count) {
  target.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  target.sendHeader("Pragma", "no-cache");
  target.sendHeader("Expires", "0");
  target.setContentLength(measurePage(body, tokens, count));
  target.send(code, "text/html; charset=utf-8", "");
  streamSection(&target, PAGE_HEAD, nullptr, 0);
  streamSection(&target, WEB_STYLE, nullptr, 0);
  streamSection(&target, PAGE_STYLE_END, nullptr, 0);
  streamSection(&target, WEB_SCRIPT, nullptr, 0);
  streamSection(&target, PAGE_BODY_OPEN, nullptr, 0);
  streamSection(&target, body, tokens, count);
  streamSection(&target, PAGE_END, nullptr, 0);
}

void sendStandalonePage(ESP8266WebServer& target, const char* body, const PageToken* tokens, size_t count) {
  target.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  target.setContentLength(streamSection(nullptr, body, tokens, count));
  target.send(200, "text/html; charset=utf-8", "");
  streamSection(&target, body, tokens, count);
}

void sendBusyPage() {
  PageToken tokens[4];
  TokenCollector page = {tokens, 0, 4};
  replaceAll(page, "__TITLE__", "正在连接 WiFi");
  replaceAll(page, "__BODY__", "设备正在连接你选择的网络，本页会瞬时断开。请连接该 WiFi，并用设备 IP 打开管理页。");
  sendStandalonePage(apServer, BUSY_PAGE, tokens, page.count);
}

void clearConnectResult() {
  if (connectAttempt.active) {
    return;
  }
  connectAttempt.job = ConnectJob::None;
  connectAttempt.resultReady = false;
  connectAttempt.succeeded = false;
  connectAttempt.restartAt = 0;
}

const char* connectStateName() {
  if (connectAttempt.active) {
    return "pending";
  }
  if (!connectAttempt.resultReady) {
    return "idle";
  }
  return connectAttempt.succeeded ? "ok" : "fail";
}

String connectStateJson() {
  String json = "{\"state\":\"";
  json += connectStateName();
  json += "\",\"job\":\"";
  switch (connectAttempt.job) {
    case ConnectJob::Probe: json += "probe"; break;
    case ConnectJob::Save: json += "save"; break;
    default: json += "none"; break;
  }
  json += "\"";
  if (!connectAttempt.active && connectAttempt.resultReady && connectAttempt.succeeded) {
    appendNetworkAddresses(json);
  }
  json += "}";
  return json;
}

void beginConnectAttempt(ConnectJob job, bool dhcpAddresses) {
  connectAttempt.job = job;
  connectAttempt.startAt = millis() + WIFI_ATTEMPT_DELAY_MS;
  connectAttempt.startedAt = 0;
  connectAttempt.active = true;
  connectAttempt.started = false;
  connectAttempt.resultReady = false;
  connectAttempt.succeeded = false;
  connectAttempt.dhcpAddresses = dhcpAddresses;
  connectAttempt.restartAt = 0;
}

void finishConnectAttempt() {
  DeviceConfig& pendingConfig = staging();
  connectAttempt.active = false;
  connectAttempt.resultReady = true;
  if (!connectAttempt.succeeded) {
    if (strlen(config.wifiSsid) > 0) {
      WiFi.begin(config.wifiSsid, config.wifiPassword);
    }
    Serial.println("WiFi 连接失败");
    releaseStaging();  // 失败就没有待保存的副本 别让它常驻 1.9KB
    return;
  }
  Serial.printf("WiFi 连接成功: %s\n", pendingConfig.wifiSsid);
  if (connectAttempt.job == ConnectJob::Probe) {
    // 探针成功后仍按住配网 AP 10 分钟 让用户接着填完再保存
    // 期间不起仪表盘 因为 apServer 与 dashboardServer 都绑 80 端口 同一时刻只能起一个
    portalHoldUntil = millis() + PORTAL_HOLD_MS;
    releaseStaging();
    return;
  }
  if (connectAttempt.job == ConnectJob::Save) {
    config = pendingConfig;
    if (connectAttempt.dhcpAddresses) {
      applyDhcpAddresses();
      Serial.println("已按路由器分配的地址信息自动填写");
    }
    saveConfig();
    portalHoldUntil = millis() + 3000;  // 保持 AP 3 秒让页面显示连接成功
    connectAttempt.restartAt = millis() + 3000;
  }
  releaseStaging();
}

void serviceConnectAttempt() {
  if (!connectAttempt.active && connectAttempt.restartAt == 0) {
    return;  // 没有连接任务就不取 staging 否则上电第一轮 loop 就常驻 1.9KB 配置副本
  }
  DeviceConfig& pendingConfig = staging();
  if (connectAttempt.active && !connectAttempt.started &&
      static_cast<int32_t>(millis() - connectAttempt.startAt) >= 0) {
    connectAttempt.started = true;
    connectAttempt.startedAt = millis();
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(pendingConfig.wifiSsid, pendingConfig.wifiPassword);
    Serial.printf("开始连接 WiFi: %s\n", pendingConfig.wifiSsid);
    return;
  }
  if (connectAttempt.active && connectAttempt.started) {
    if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == String(pendingConfig.wifiSsid)) {
      connectAttempt.succeeded = true;
      finishConnectAttempt();
    } else if (millis() - connectAttempt.startedAt >= WIFI_CONNECT_TIMEOUT_MS) {
      connectAttempt.succeeded = false;
      finishConnectAttempt();
    }
  }
  if (connectAttempt.restartAt != 0 && static_cast<int32_t>(millis() - connectAttempt.restartAt) >= 0) {
    ESP.restart();
  }
}

struct PageField {
  const char* token;
  const char* value;
};

void addEscapedFields(TokenCollector& page, const PageField* fields, size_t count) {
  for (size_t index = 0; index < count; index++) {
    replaceAll(page, fields[index].token, htmlEscape(fields[index].value));
  }
}

void sendDashboardPage(ESP8266WebServer& target, int code = 200, const String& message = "", const char* kind = "") {
  PageToken* tokens = new PageToken[MAX_PAGE_TOKENS];
  TokenCollector page = {tokens, 0, MAX_PAGE_TOKENS};
  const PageField fields[] = {
    {"__SSID__", config.wifiSsid},
    {"__IP__", config.staticIp},
    {"__GATEWAY__", config.gateway},
    {"__SUBNET__", config.subnet},
    {"__DNS__", config.dns},
    {"__HOSTNAME__", config.ddnsHostname},
    {"__DDNS_USERNAME__", config.ddnsUsername},
    {"__DDNS_URL__", config.ddnsUrl},
    {"__ALIYUN_ID__", config.aliyunAccessKeyId},
    {"__ALIYUN_DOMAIN__", config.aliyunDomainName},
    {"__ALIYUN_RR__", config.aliyunRR},
    {"__CF_ZONE__", config.cloudflareZoneId},
    {"__CF_RECORD__", config.cloudflareRecordId},
    {"__TX_ID__", config.tencentSecretId},
    {"__TX_DOMAIN__", config.tencentDomain},
    {"__TX_SUBDOMAIN__", config.tencentSubDomain},
    {"__IP_URL__", config.ddnsIpUrl},
    {"__SUCCESS__", config.ddnsSuccess},
    {"__BODY__", config.ddnsBody},
    {"__HEADERS__", config.ddnsHeaders},
  };
  bool connected = WiFi.status() == WL_CONNECTED;
  replaceAll(page, "__MESSAGE__", messageBlock(message, kind));
  addEscapedFields(page, fields, sizeof(fields) / sizeof(fields[0]));
  replaceAll(page, "__AP_SSID__", SETUP_AP_SSID);
  replaceAll(page, "__STATUS__", connected ? "已连接" : "未连接");
  replaceAll(page, "__STATUS_KEY__", connected ? "val.on" : "val.off");
  replaceAll(page, "__LAN_IP__", WiFi.localIP().toString());
  replaceAll(page, "__PUBLIC_IP__", currentDdnsIp.length() ? currentDdnsIp : "未获取");
  replaceAll(page, "__WAN_KEY__", currentDdnsIp.length() ? "" : "val.none");
  replaceAll(page, "__PROVIDER__", htmlEscape(config.ddnsProvider));
  replaceAll(page, "__METHOD__", htmlEscape(config.ddnsMethod));
  replaceAll(page, "__ALIYUN_TYPE__", htmlEscape(config.aliyunType));
  replaceAll(page, "__TX_TYPE__", htmlEscape(config.tencentRecordType));
  replaceAll(page, "__PORT__", String(config.webPort));
  replaceAll(page, "__INTERVAL__", String(config.ddnsIntervalSec));
  replaceAll(page, "__RETRY__", String(config.ddnsRetrySec));
  replaceAll(page, "__FORCE__", String(config.ddnsForceSec));
  replaceAll(page, "__TLS_CHECKED__", config.tlsInsecure ? "" : " checked");
  sendHtmlPage(target, code, WEB_DASHBOARD_BODY, tokens, page.count);
  delete[] tokens;
}

void sendSetupPage(ESP8266WebServer& target, int code = 200, const String& message = "", const char* kind = "") {
  PageToken* tokens = new PageToken[MAX_PAGE_TOKENS];
  TokenCollector page = {tokens, 0, MAX_PAGE_TOKENS};
  const PageField fields[] = {
    {"__IP__", config.staticIp},
    {"__GATEWAY__", config.gateway},
    {"__SUBNET__", config.subnet},
    {"__DNS__", config.dns},
  };
  replaceAll(page, "__MESSAGE__", messageBlock(message, kind));
  addEscapedFields(page, fields, sizeof(fields) / sizeof(fields[0]));
  replaceAll(page, "__AP_SSID__", SETUP_AP_SSID);
  replaceAll(page, "__AP_IP__", WiFi.softAPIP().toString());
  replaceAll(page, "__SSID__", htmlEscape(config.wifiSsid));
  replaceAll(page, "__PORT__", String(config.webPort));
  replaceAll(page, "__CONNECT_STATE__", connectStateName());
  sendHtmlPage(target, code, WEB_SETUP_BODY, tokens, page.count);
  delete[] tokens;
}

String escapeJson(const String& value) {
  String escaped;
  escaped.reserve(value.length() + 8);
  for (size_t index = 0; index < value.length(); index++) {
    char character = value[index];
    if (character == '"' || character == '\\') {
      escaped += '\\';
      escaped += character;
      continue;
    }
    if (static_cast<uint8_t>(character) >= 0x20) {
      escaped += character;
    }
  }
  return escaped;
}

void handleApRoot() {
  String message;
  const char* kind = "";
  if (connectAttempt.resultReady && !connectAttempt.succeeded) {
    // 探针失败和保存失败是两件事 文案别混
    message = connectAttempt.job == ConnectJob::Probe
                  ? "上次测试连接失败：无法连接该 WiFi，请检查名称与密码后重试。"
                  : "上次保存失败：无法连接该 WiFi，请检查名称与密码后重试。";
    kind = "err";
  }
  clearConnectResult();
  sendSetupPage(apServer, 200, message, kind);
}

String buildScanJson() {
  String json = "[";
  String seen[MAX_SCAN_RESULTS];
  size_t seenCount = 0;
  int found = WiFi.scanNetworks(false, true);
  for (int index = 0; index < found && seenCount < MAX_SCAN_RESULTS; index++) {
    String ssid = WiFi.SSID(index);
    if (ssid.length() == 0) {
      continue;
    }
    bool duplicate = false;
    for (size_t check = 0; check < seenCount; check++) {
      if (seen[check] == ssid) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    seen[seenCount++] = ssid;
    if (seenCount > 1) {
      json += ",";
    }
    json += "{\"s\":\"" + escapeJson(ssid) + "\",\"r\":" + String(WiFi.RSSI(index)) + "}";
  }
  json += "]";
  WiFi.scanDelete();
  return json;
}

void handleApScan() {
  sendJson(apServer, 200, buildScanJson());
}

void handleDashboardScan() {
  sendJson(dashboardServer, 200, buildScanJson());
}

void handleApNotFound() {
  redirectToRoot(apServer);
}

void handleApNetInfo() {
  sendJson(apServer, 200, currentNetworkJson(WiFi.status() == WL_CONNECTED));
}

void handleApConnectState() {
  sendJson(apServer, 200, connectStateJson());
}

void handleApProbe() {
  if (apServer.method() == HTTP_GET || connectAttempt.active) {
    sendJson(apServer, 200, connectStateJson());
    return;
  }
  DeviceConfig& pendingConfig = staging();
  String ssid = apServer.arg("ssid");
  ssid.trim();
  if (ssid.length() == 0) {
    sendJson(apServer, 400, "{\"state\":\"fail\",\"reason\":\"ssid\"}");
    return;
  }
  pendingConfig = config;
  copyText(pendingConfig.wifiSsid, sizeof(pendingConfig.wifiSsid), ssid);
  applySecretValue(pendingConfig.wifiPassword, sizeof(pendingConfig.wifiPassword), apServer.arg("wifiPassword"));
  Serial.printf("测试连接 %s\n", pendingConfig.wifiSsid);
  beginConnectAttempt(ConnectJob::Probe, false);
  sendJson(apServer, 200, connectStateJson());
}

void handleDashboardNetInfo() {
  sendJson(dashboardServer, 200, currentNetworkJson(WiFi.status() == WL_CONNECTED));
}

void handleApSave() {
  if (connectAttempt.active) {
    sendSetupPage(apServer, 409, "上一次连接仍在进行，请稍候。", "err");
    return;
  }
  String ipText = apServer.arg("ip");
  String gatewayText = apServer.arg("gateway");
  String subnetText = apServer.arg("subnet");
  String dnsText = apServer.arg("dns");
  if (!isIpv4Text(ipText)) {
    sendSetupPage(apServer, 400, "设备 IP 格式不正确，请填写如 192.168.1.50。", "err");
    return;
  }
  if (!isIpv4Text(gatewayText)) {
    sendSetupPage(apServer, 400, "网关格式不正确，请填写如 192.168.1.1。", "err");
    return;
  }
  if (!isIpv4Text(subnetText)) {
    sendSetupPage(apServer, 400, "子网掩码格式不正确，请填写如 255.255.255.0。", "err");
    return;
  }
  if (!isIpv4Text(dnsText)) {
    sendSetupPage(apServer, 400, "DNS 格式不正确，请填写如 8.8.8.8。", "err");
    return;
  }
  DeviceConfig& pendingConfig = staging();
  pendingConfig = config;
  copyText(pendingConfig.wifiSsid, sizeof(pendingConfig.wifiSsid), apServer.arg("ssid"));
  applySecretValue(pendingConfig.wifiPassword, sizeof(pendingConfig.wifiPassword), apServer.arg("wifiPassword"));
  applySecretValue(pendingConfig.apPassword, sizeof(pendingConfig.apPassword), apServer.arg("apPassword"));
  copyText(pendingConfig.staticIp, sizeof(pendingConfig.staticIp), ipText);
  copyText(pendingConfig.gateway, sizeof(pendingConfig.gateway), gatewayText);
  copyText(pendingConfig.subnet, sizeof(pendingConfig.subnet), subnetText);
  copyText(pendingConfig.dns, sizeof(pendingConfig.dns), dnsText);
  uint16_t port = 0;
  if (!parsePort(apServer.arg("port"), port)) {
    sendSetupPage(apServer, 400, "Web 端口需为 1-65535 之间的整数。", "err");
    return;
  }
  pendingConfig.webPort = port;
  String ssid = pendingConfig.wifiSsid;
  ssid.trim();
  if (ssid.length() == 0) {
    sendSetupPage(apServer, 400, "请填写或选择 WiFi 名称。", "err");
    return;
  }
  if (strlen(pendingConfig.apPassword) < AP_PASSWORD_MIN_LENGTH) {
    sendSetupPage(apServer, 400, "配置 AP 密码至少需要 8 位。", "err");
    return;
  }
  Serial.printf("尝试连接 WiFi: %s\n", pendingConfig.wifiSsid);
  beginConnectAttempt(ConnectJob::Save, apServer.arg("autoNet") == "1");
  sendBusyPage();
}

void startSetupPortal() {
  if (setupPortalActive) {
    return;
  }
  if (serverStarted) {
    dashboardServer.stop();
    serverStarted = false;
  }
  WiFi.mode(WIFI_AP_STA);
  portalHoldUntil = 0;
  bool secured = strlen(config.apPassword) >= AP_PASSWORD_MIN_LENGTH;
  WiFi.softAP(SETUP_AP_SSID, secured ? config.apPassword : nullptr);
  delay(SETUP_AP_CHANNEL_DELAY_MS);
  if (!apRoutesReady) {
    apServer.on("/", HTTP_GET, handleApRoot);
    apServer.on("/scan", HTTP_GET, handleApScan);
    apServer.on("/netinfo", HTTP_GET, handleApNetInfo);
    apServer.on("/connectstate", HTTP_GET, handleApConnectState);
    apServer.on("/probe", HTTP_POST, handleApProbe);
    apServer.on("/probe", HTTP_GET, handleApProbe);
    apServer.on("/save", HTTP_POST, handleApSave);
    apServer.onNotFound(handleApNotFound);
    apRoutesReady = true;
  }
  apServer.begin();
  setupPortalActive = true;
  Serial.printf("配置模式: 连接 %s%s，打开 http://%s\n",
                SETUP_AP_SSID,
                secured ? "（使用已设置的 AP 密码）" : "（无需密码）",
                WiFi.softAPIP().toString().c_str());
}

void stopSetupPortal() {
  if (!setupPortalActive) {
    return;
  }
  apServer.stop();
  WiFi.softAPdisconnect(true);
  setupPortalActive = false;
}

void handleRoot() {
  sendDashboardPage(dashboardServer, 200);
}

bool applyFormConfig(ESP8266WebServer& source, String& error) {
  String ipText = source.arg("ip");
  String gatewayText = source.arg("gateway");
  String subnetText = source.arg("subnet");
  String dnsText = source.arg("dns");
  if (!isIpv4Text(ipText)) {
    error = "设备 IP 格式不正确，请填写如 192.168.1.50。";
    return false;
  }
  if (!isIpv4Text(gatewayText)) {
    error = "网关格式不正确，请填写如 192.168.1.1。";
    return false;
  }
  if (!isIpv4Text(subnetText)) {
    error = "子网掩码格式不正确，请填写如 255.255.255.0。";
    return false;
  }
  if (!isIpv4Text(dnsText)) {
    error = "DNS 格式不正确，请填写如 8.8.8.8。";
    return false;
  }
  DeviceConfig& pendingConfig = staging();
  pendingConfig = config;
  copyText(pendingConfig.wifiSsid, sizeof(pendingConfig.wifiSsid), source.arg("ssid"));
  applySecretValue(pendingConfig.wifiPassword, sizeof(pendingConfig.wifiPassword), source.arg("wifiPassword"));
  copyText(pendingConfig.staticIp, sizeof(pendingConfig.staticIp), ipText);
  copyText(pendingConfig.gateway, sizeof(pendingConfig.gateway), gatewayText);
  copyText(pendingConfig.subnet, sizeof(pendingConfig.subnet), subnetText);
  copyText(pendingConfig.dns, sizeof(pendingConfig.dns), dnsText);
  copyText(pendingConfig.ddnsHostname, sizeof(pendingConfig.ddnsHostname), source.arg("hostname"));
  copyText(pendingConfig.ddnsUsername, sizeof(pendingConfig.ddnsUsername), source.arg("ddnsUsername"));
  applySecretValue(pendingConfig.ddnsPassword, sizeof(pendingConfig.ddnsPassword), source.arg("ddnsPassword"));
  copyText(pendingConfig.ddnsUrl, sizeof(pendingConfig.ddnsUrl), source.arg("ddnsUrl"));
  copyText(pendingConfig.ddnsProvider, sizeof(pendingConfig.ddnsProvider), source.arg("ddnsProvider"));
  copyText(pendingConfig.aliyunAccessKeyId, sizeof(pendingConfig.aliyunAccessKeyId), source.arg("aliyunAccessKeyId"));
  applySecretValue(pendingConfig.aliyunAccessKeySecret, sizeof(pendingConfig.aliyunAccessKeySecret), source.arg("aliyunAccessKeySecret"));
  copyText(pendingConfig.aliyunDomainName, sizeof(pendingConfig.aliyunDomainName), source.arg("aliyunDomainName"));
  copyText(pendingConfig.aliyunRR, sizeof(pendingConfig.aliyunRR), source.arg("aliyunRR"));
  copyText(pendingConfig.aliyunType, sizeof(pendingConfig.aliyunType), source.arg("aliyunType"));
  applySecretValue(pendingConfig.cloudflareApiToken, sizeof(pendingConfig.cloudflareApiToken), source.arg("cloudflareApiToken"));
  copyText(pendingConfig.cloudflareZoneId, sizeof(pendingConfig.cloudflareZoneId), source.arg("cloudflareZoneId"));
  copyText(pendingConfig.cloudflareRecordId, sizeof(pendingConfig.cloudflareRecordId), source.arg("cloudflareRecordId"));
  copyText(pendingConfig.tencentSecretId, sizeof(pendingConfig.tencentSecretId), source.arg("tencentSecretId"));
  applySecretValue(pendingConfig.tencentSecretKey, sizeof(pendingConfig.tencentSecretKey), source.arg("tencentSecretKey"));
  copyText(pendingConfig.tencentDomain, sizeof(pendingConfig.tencentDomain), source.arg("tencentDomain"));
  copyText(pendingConfig.tencentSubDomain, sizeof(pendingConfig.tencentSubDomain), source.arg("tencentSubDomain"));
  copyText(pendingConfig.tencentRecordType, sizeof(pendingConfig.tencentRecordType), source.arg("tencentRecordType"));
  copyText(pendingConfig.ddnsIpUrl, sizeof(pendingConfig.ddnsIpUrl), source.arg("ddnsIpUrl"));
  copyText(pendingConfig.ddnsSuccess, sizeof(pendingConfig.ddnsSuccess), source.arg("ddnsSuccess"));
  copyText(pendingConfig.ddnsBody, sizeof(pendingConfig.ddnsBody), source.arg("ddnsBody"));
  copyText(pendingConfig.ddnsHeaders, sizeof(pendingConfig.ddnsHeaders), source.arg("ddnsHeaders"));
  normalizeProvider(pendingConfig.ddnsProvider, sizeof(pendingConfig.ddnsProvider));
  normalizeRecordType(pendingConfig.aliyunType, sizeof(pendingConfig.aliyunType));
  normalizeRecordType(pendingConfig.tencentRecordType, sizeof(pendingConfig.tencentRecordType));
  String method = source.arg("ddnsMethod");
  method.toUpperCase();
  copyText(pendingConfig.ddnsMethod, sizeof(pendingConfig.ddnsMethod), method == DDNS_POST ? DDNS_POST : DDNS_GET);
  pendingConfig.tlsInsecure = source.arg("tlsInsecure") == "1" ? 1 : 0;
  uint16_t port = 0;
  if (!parsePort(source.arg("port"), port)) {
    error = "Web 端口需为 1-65535 之间的整数。";
    return false;
  }
  pendingConfig.webPort = port;
  long interval = source.arg("ddnsIntervalSec").toInt();
  if (interval < static_cast<long>(DDNS_INTERVAL_MIN_SEC) || interval > static_cast<long>(DDNS_INTERVAL_MAX_SEC)) {
    error = "DDNS 检查间隔需在 10-604800 秒之间。";
    return false;
  }
  long retry = source.arg("ddnsRetrySec").toInt();
  if (retry < static_cast<long>(DDNS_RETRY_MIN_SEC) || retry > static_cast<long>(DDNS_RETRY_MAX_SEC)) {
    error = "DDNS 失败重试间隔需在 10-3600 秒之间。";
    return false;
  }
  long force = source.arg("ddnsForceSec").toInt();
  if (force < static_cast<long>(DDNS_FORCE_MIN_SEC) || force > static_cast<long>(DDNS_FORCE_MAX_SEC)) {
    error = "DDNS 强制更新间隔需在 600-2592000 秒之间。";
    return false;
  }
  pendingConfig.ddnsIntervalSec = static_cast<uint32_t>(interval);
  pendingConfig.ddnsRetrySec = static_cast<uint32_t>(retry);
  pendingConfig.ddnsForceSec = static_cast<uint32_t>(force);
  applySecretValue(pendingConfig.apPassword, sizeof(pendingConfig.apPassword), source.arg("apPassword"));
  if (strlen(pendingConfig.apPassword) < AP_PASSWORD_MIN_LENGTH) {
    error = "配置 AP 密码至少需要 8 位。";
    return false;
  }
  config = pendingConfig;
  return true;
}

void handleSave() {
  String error;
  if (!applyFormConfig(dashboardServer, error)) {
    sendDashboardPage(dashboardServer, 400, error, "err");
    return;
  }
  saveConfig();
  releaseStaging();
  sendDashboardPage(dashboardServer, 200, "配置已保存，设备正在重启。", "ok");
  delay(RESTART_DELAY_MS);
  ESP.restart();
}

void startWebServer() {
  if (serverStarted) {
    return;
  }
  if (!dashboardRoutesReady) {
    dashboardServer.on("/", HTTP_GET, handleRoot);
    dashboardServer.on("/netinfo", HTTP_GET, handleDashboardNetInfo);
    dashboardServer.on("/scan", HTTP_GET, handleDashboardScan);
    dashboardServer.on("/save", HTTP_POST, handleSave);
    dashboardRoutesReady = true;
  }
  dashboardServer.begin(config.webPort);
  serverStarted = true;
  Serial.printf("Web 服务: http://%s:%u\n", WiFi.localIP().toString().c_str(), config.webPort);
}
}

bool saveConfig() {
  config.magic = CONFIG_MAGIC;
  config.crc = configChecksum();
  EEPROM.put(0, config);
  if (EEPROM.commit()) {
    return true;
  }
  Serial.println("配置写入 EEPROM 失败");
  return false;
}

void setup() {
  Serial.begin(115200);
  delay(100);
  loadConfig();
  if (connectWifi()) {
    startClock();
    startWebServer();
    updateDdns();
  } else {
    startSetupPortal();
  }
}

void loop() {
  serviceConnectAttempt();
  if (setupPortalActive) {
    apServer.handleClient();
    if (!connectAttempt.active) {
      bool hold = portalHoldUntil != 0 && static_cast<int32_t>(millis() - portalHoldUntil) < 0;
      bool backToConfiguredNetwork = strlen(config.wifiSsid) > 0 &&
                                     WiFi.status() == WL_CONNECTED &&
                                     WiFi.SSID() == String(config.wifiSsid);
      if (!hold && backToConfiguredNetwork) {
        stopSetupPortal();
      }
    }
  } else if (connectAttempt.active) {
    startSetupPortal();
    apServer.handleClient();
  } else if (WiFi.status() == WL_CONNECTED) {
    if (!serverStarted) {
      startClock();
      startWebServer();
      updateDdns();
    }
    dashboardServer.handleClient();
    if (static_cast<int32_t>(millis() - nextDdnsAttempt) >= 0) {
      updateDdns();
    }
  } else {
    if (serverStarted) {
      dashboardServer.stop();
      serverStarted = false;
    }
    if (millis() - lastReconnectMs >= WIFI_RETRY_INTERVAL_MS) {
      lastReconnectMs = millis();
      portalFallbackAt = lastReconnectMs + PORTAL_FALLBACK_DELAY_MS;  // 重连尝试后仍不成功 5 秒就开 AP
      Serial.println("WiFi 已断开，尝试重连");
      WiFi.reconnect();
    }
    if (static_cast<int32_t>(millis() - portalFallbackAt) >= 0) {
      startSetupPortal();
    }
  }
  delay(2);
}
