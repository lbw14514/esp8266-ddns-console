#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266Ping.h>
#include <cstring>
#include "app_context.h"

namespace {

bool parseIp(const char* text, IPAddress& address) {
  return address.fromString(text);
}

bool configureStaticIp() {
  IPAddress ip;
  IPAddress gateway;
  IPAddress subnet;
  IPAddress dns;
  if (!parseIp(config.staticIp, ip) || !parseIp(config.gateway, gateway) ||
      !parseIp(config.subnet, subnet) || !parseIp(config.dns, dns)) {
    return false;
  }
  return WiFi.config(ip, gateway, subnet, dns);
}

uint32_t ipToNumber(const IPAddress& address) {
  return (static_cast<uint32_t>(address[0]) << 24) |
         (static_cast<uint32_t>(address[1]) << 16) |
         (static_cast<uint32_t>(address[2]) << 8) |
         address[3];
}

IPAddress numberToIp(uint32_t value) {
  return IPAddress((value >> 24) & 0xff, (value >> 16) & 0xff,
                   (value >> 8) & 0xff, value & 0xff);
}

bool findAvailableIp(IPAddress& selectedIp, bool& timedOut) {
  timedOut = false;
  IPAddress preferredIp;
  IPAddress gateway;
  IPAddress subnet;
  IPAddress dns;
  if (!parseIp(config.staticIp, preferredIp) || !parseIp(config.gateway, gateway) ||
      !parseIp(config.subnet, subnet) || !parseIp(config.dns, dns)) {
    return false;
  }
  uint32_t network = ipToNumber(preferredIp) & ipToNumber(subnet);
  uint32_t broadcast = network | ~ipToNumber(subnet);
  uint32_t candidate = ipToNumber(preferredIp);
  if (candidate <= network || candidate >= broadcast) {
    candidate = network + 1;
  }
  uint32_t scanStart = millis();
  while (candidate < broadcast) {
    if (millis() - scanStart >= IP_SCAN_BUDGET_MS) {
      Serial.printf("静态 IP 顺延超过 %u 秒仍未找到可用地址\n", static_cast<unsigned>(IP_SCAN_BUDGET_MS / 1000));
      timedOut = true;
      return false;
    }
    IPAddress candidateIp = numberToIp(candidate);
    if (candidateIp == WiFi.localIP() || !Ping.ping(candidateIp, 1)) {  // 只探测 1 次 单次超时约 1 秒 待测
      selectedIp = candidateIp;
      return true;
    }
    Serial.printf("IP %s 已占用，顺延测试\n", candidateIp.toString().c_str());
    candidate++;
  }
  return false;
}

bool connectWithAvailableStaticIp() {
  IPAddress selectedIp;
  bool timedOut = false;
  if (!findAvailableIp(selectedIp, timedOut)) {
    if (timedOut && WiFi.status() == WL_CONNECTED) {
      Serial.println("静态 IP 探测超时，先按 DHCP 地址继续运行");
      return true;
    }
    return false;
  }
  if (selectedIp.toString() != String(config.staticIp)) {
    Serial.printf("静态 IP 冲突，改用 %s\n", selectedIp.toString().c_str());
    copyText(config.staticIp, sizeof(config.staticIp), selectedIp.toString());
    saveConfig();
  }
  WiFi.disconnect();
  delay(100);
  if (!configureStaticIp()) {
    return false;
  }
  WiFi.begin(config.wifiSsid, config.wifiPassword);
  uint32_t startedAt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startedAt < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}
}

bool connectWifi() {
  if (strlen(config.wifiSsid) == 0) {
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
  WiFi.begin(config.wifiSsid, config.wifiPassword);
  uint32_t startedAt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startedAt < WIFI_CONNECT_TIMEOUT_MS) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  return connectWithAvailableStaticIp();
}
