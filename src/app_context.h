#pragma once

// main.cpp net_wifi.cpp net_ddns.cpp 三处共用的类型 常量 全局状态
// 配置结构体布局直接对应 EEPROM 内容 增删字段必须同步改 main.cpp 里的 CONFIG_MAGIC

#include <Arduino.h>
#include <time.h>
#include <cstddef>
#include <cstdint>

constexpr uint16_t WIFI_CONNECT_TIMEOUT_MS = 15000;  // 估算 待测 超过 15 秒未连上按失败处理
constexpr uint32_t IP_SCAN_BUDGET_MS = 30000;  // 估算 待测 静态 IP 顺延总时限 满网段时单次 ping 约 1 秒
constexpr time_t MIN_VALID_EPOCH = 1000000000;  // 2001-09-09 2001 年前的时钟视为未校时
constexpr char CALLBACK_RECORD_TYPE[] = "A";
constexpr char CALLBACK_RECORD_TTL[] = "600";
const char ALIYUN_API_HOST[] = "https://alidns.aliyuncs.com/?";
const char ALIYUN_API_VERSION[] = "2015-01-09";
const char DNSPOD_API_HOST[] = "https://dnspod.tencentcloudapi.com";
const char DNSPOD_API_NAME[] = "dnspod.tencentcloudapi.com";
const char DNSPOD_SERVICE[] = "dnspod";
const char DNSPOD_API_VERSION[] = "2021-03-23";

const char* const DEFAULT_PUBLIC_IP_APIS[] = {
  "https://ipv4.icanhazip.com",
  "https://api.ipify.org",
  "https://checkip.amazonaws.com",
  "https://ifconfig.me/ip"
};
constexpr size_t DEFAULT_PUBLIC_IP_API_COUNT = sizeof(DEFAULT_PUBLIC_IP_APIS) / sizeof(DEFAULT_PUBLIC_IP_APIS[0]);

struct DeviceConfig {
  uint32_t magic;
  char wifiSsid[33];
  char wifiPassword[65];
  char staticIp[16];
  char gateway[16];
  char subnet[16];
  char dns[16];
  char ddnsHostname[96];
  char ddnsUsername[48];
  char ddnsPassword[64];
  char ddnsUrl[192];
  char ddnsProvider[16];
  char aliyunAccessKeyId[64];
  char aliyunAccessKeySecret[96];
  char aliyunDomainName[96];
  char aliyunRR[64];
  char aliyunType[8];
  char cloudflareApiToken[96];
  char cloudflareZoneId[40];
  char cloudflareRecordId[40];
  char tencentSecretId[64];
  char tencentSecretKey[96];
  char tencentDomain[96];
  char tencentSubDomain[64];
  char tencentRecordType[8];
  char ddnsIpUrl[128];
  char ddnsSuccess[32];
  char ddnsMethod[8];
  char ddnsBody[256];
  char ddnsHeaders[256];
  char apPassword[65];
  uint32_t ddnsIntervalSec;
  uint32_t ddnsRetrySec;
  uint32_t ddnsForceSec;
  uint16_t webPort;
  uint8_t tlsInsecure;
  uint32_t crc;
};

extern DeviceConfig config;
extern String currentDdnsIp;
extern String lastDdnsIp;
extern uint32_t lastDdnsSync;
extern uint32_t nextDdnsAttempt;

// 这三处定义在 main.cpp 供 net_wifi.cpp 与 net_ddns.cpp 调用
bool copyText(char* target, size_t targetSize, const String& value);
bool saveConfig();

// net_wifi.cpp
bool connectWifi();

// net_ddns.cpp
void updateDdns();
