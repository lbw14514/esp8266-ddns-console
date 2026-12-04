#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ArduinoJson.h>
#include <bearssl/bearssl_hmac.h>
#include <bearssl/bearssl_hash.h>
#include <memory>
#include <cstdint>
#include <cstring>
#include <time.h>
#include "app_context.h"
#include "tls_roots.h"

namespace {

// 只截取 scheme:// 到下一个 / 之间的主机段 否则 query 或 path 里带厂商域名会选错信任根
String hostFromUrl(const String& url) {
  int schemeAt = url.indexOf("://");
  if (schemeAt < 0) {
    return String();
  }
  int hostStart = schemeAt + 3;
  int hostEnd = url.indexOf('/', hostStart);
  String host = hostEnd < 0 ? url.substring(hostStart) : url.substring(hostStart, hostEnd);
  int userAt = host.lastIndexOf('@');
  if (userAt >= 0) {
    host = host.substring(userAt + 1);
  }
  int portAt = host.indexOf(':');
  if (portAt >= 0) {
    host = host.substring(0, portAt);
  }
  host.toLowerCase();
  return host;
}

// 主机名等于后缀或为其子域才算匹配 避免 amazonaws.com 出现在别处也命中
bool hostMatches(const String& host, const char* suffix) {
  size_t length = strlen(suffix);
  if (host.length() == length) {
    return host.equalsIgnoreCase(suffix);
  }
  return host.length() > length && host.endsWith(String(".") + suffix);
}

const char* rootPemForUrl(const String& url) {
  String host = hostFromUrl(url);
  if (hostMatches(host, "ipify.org") || hostMatches(host, "icanhazip.com") || hostMatches(host, "cloudflare.com")) {
    return TLS_ROOT_GTS_R4;
  }
  if (hostMatches(host, "amazonaws.com")) {
    return TLS_ROOT_AMAZON_CA1;
  }
  if (hostMatches(host, "aliyuncs.com")) {
    return TLS_ROOT_GLOBALSIGN_R3;
  }
  if (hostMatches(host, "tencentcloudapi.com")) {
    return TLS_ROOT_DIGICERT_G2;
  }
  return TLS_ROOT_ISRG_X1;
}

struct SecureConnection {
  std::unique_ptr<BearSSL::X509List> anchors;
  std::unique_ptr<BearSSL::WiFiClientSecure> client;

  explicit SecureConnection(const String& url) {
    client.reset(new BearSSL::WiFiClientSecure);
    if (config.tlsInsecure) {
      client->setInsecure();
      return;
    }
    anchors.reset(new BearSSL::X509List(rootPemForUrl(url)));
    if (anchors->getCount() == 0) {
      Serial.println("证书信任根加载失败，本次请求将失败");
    }
    client->setTrustAnchors(anchors.get());
    client->setBufferSizes(4096, 512);  // 4KB 接收缓冲启用 RFC 6066 最大分片扩展 握手内存约 10KB 见 TECHNICAL
  }
};

bool isCallbackRecordType(const char* recordType) {
  return strcmp(recordType, CALLBACK_RECORD_TYPE) == 0;
}

uint32_t randomWord() {
  return RANDOM_REG32;
}

String makeNonce() {
  String nonce(ESP.getChipId(), HEX);
  nonce += '-'; nonce += String(randomWord(), HEX);
  nonce += '-'; nonce += String(micros(), HEX);
  nonce += '-'; nonce += String(ESP.getCycleCount(), HEX);
  return nonce;
}

bool waitForNetworkTime(uint32_t timeoutMs);

String replacePlaceholders(String url) {
  url.replace("{hostname}", config.ddnsHostname);
  url.replace("{ip}", currentDdnsIp);
  url.replace("{user}", config.ddnsUsername);
  url.replace("{password}", config.ddnsPassword);
  url.replace("#{domain}", config.ddnsHostname);
  url.replace("#{ip}", currentDdnsIp);
  url.replace("#{recordType}", CALLBACK_RECORD_TYPE);
  url.replace("#{ttl}", CALLBACK_RECORD_TTL);
  return url;
}

String httpGetBody(const String& url, int& status) {
  SecureConnection secure(url);
  HTTPClient http;
  if (!http.begin(*secure.client, url)) {
    status = -1;
    return "";
  }
  status = http.GET();
  if (status < 0 && !config.tlsInsecure) {
    char message[128];
    secure.client->getLastSSLError(message, sizeof(message));
    Serial.printf("[tls] %s => %s\n", url.c_str(), message);
  }
  String body = http.getString();
  http.end();
  return body;
}

String fetchPublicIp() {
  if (!config.tlsInsecure && !waitForNetworkTime(5000)) {
    Serial.println("系统时间未就绪，跳过公网 IP 获取");
    return "";
  }
  String urls[DEFAULT_PUBLIC_IP_API_COUNT + 1];
  size_t urlCount = 0;
  if (strlen(config.ddnsIpUrl) > 0) {
    urls[urlCount++] = config.ddnsIpUrl;
  }
  for (size_t index = 0; index < DEFAULT_PUBLIC_IP_API_COUNT; index++) {
    if (urlCount == 0 || urls[0] != DEFAULT_PUBLIC_IP_APIS[index]) {
      urls[urlCount++] = DEFAULT_PUBLIC_IP_APIS[index];
    }
  }
  for (size_t index = 0; index < urlCount; index++) {
    int status = 0;
    String address = httpGetBody(urls[index], status);
    address.trim();
    IPAddress parsed;
    if (status == 200 && parsed.fromString(address)) {
      Serial.printf("公网 IP: %s <- %s\n", address.c_str(), urls[index].c_str());
      return address;
    }
    Serial.printf("公网 IP 接口失败: %s (%d)\n", urls[index].c_str(), status);
  }
  return "";
}

bool ddnsResponseOk(int status, const String& response) {
  if (status < 200 || status >= 300) {
    return false;
  }
  return strlen(config.ddnsSuccess) == 0 || response.indexOf(config.ddnsSuccess) >= 0;
}

void addCallbackHeaders(HTTPClient& http) {
  String headers = replacePlaceholders(config.ddnsHeaders);
  int start = 0;
  while (start < static_cast<int>(headers.length())) {
    int end = headers.indexOf('\n', start);
    if (end < 0) {
      end = headers.length();
    }
    String line = headers.substring(start, end);
    line.trim();
    int separator = line.indexOf(':');
    if (separator > 0) {
      String name = line.substring(0, separator);
      String value = line.substring(separator + 1);
      name.trim();
      value.trim();
      http.addHeader(name, value);
    }
    start = end + 1;
  }
}

String percentEncode(const String& value) {
  const char hex[] = "0123456789ABCDEF";
  String encoded;
  for (size_t index = 0; index < value.length(); index++) {
    unsigned char character = value[index];
    if (isalnum(character) || character == '-' || character == '_' || character == '.' || character == '~') {
      encoded += static_cast<char>(character);
    } else {
      encoded += '%';
      encoded += hex[(character >> 4) & 0x0f];
      encoded += hex[character & 0x0f];
    }
  }
  return encoded;
}

// 核心没有可靠的 base64 导出接口 只为 40 字节以内的签名引一个库不划算 自写更省 flash
String base64Encode(const uint8_t* data, size_t length) {
  const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String result;
  for (size_t index = 0; index < length; index += 3) {
    uint32_t block = static_cast<uint32_t>(data[index]) << 16;
    if (index + 1 < length) {
      block |= static_cast<uint32_t>(data[index + 1]) << 8;
    }
    if (index + 2 < length) {
      block |= data[index + 2];
    }
    result += alphabet[(block >> 18) & 0x3f];
    result += alphabet[(block >> 12) & 0x3f];
    result += index + 1 < length ? alphabet[(block >> 6) & 0x3f] : '=';
    result += index + 2 < length ? alphabet[block & 0x3f] : '=';
  }
  return result;
}

String hmacSha1Base64(const String& key, const String& message) {
  br_hmac_key_context keyContext;
  br_hmac_context hmacContext;
  uint8_t digest[20];
  br_hmac_key_init(&keyContext, &br_sha1_vtable, key.c_str(), key.length());
  br_hmac_init(&hmacContext, &keyContext, sizeof(digest));
  br_hmac_update(&hmacContext, message.c_str(), message.length());
  br_hmac_out(&hmacContext, digest);
  return base64Encode(digest, sizeof(digest));
}

void hmacSha256(const String& key, const String& message, uint8_t* output) {
  br_hmac_key_context keyContext;
  br_hmac_context hmacContext;
  br_hmac_key_init(&keyContext, &br_sha256_vtable, key.c_str(), key.length());
  br_hmac_init(&hmacContext, &keyContext, 32);
  br_hmac_update(&hmacContext, message.c_str(), message.length());
  br_hmac_out(&hmacContext, output);
}

String toHex(const uint8_t* data, size_t length) {
  const char hex[] = "0123456789abcdef";
  String result;
  for (size_t index = 0; index < length; index++) {
    result += hex[(data[index] >> 4) & 0x0f];
    result += hex[data[index] & 0x0f];
  }
  return result;
}

String sha256Hex(const String& value) {
  br_sha256_context context;
  uint8_t digest[32];
  br_sha256_init(&context);
  br_sha256_update(&context, value.c_str(), value.length());
  br_sha256_out(&context, digest);
  return toHex(digest, sizeof(digest));
}

String hmacSha256Hex(const String& key, const String& message) {
  uint8_t digest[32];
  hmacSha256(key, message, digest);
  return toHex(digest, sizeof(digest));
}

String utcTimestamp() {
  time_t now = time(nullptr);
  if (now < MIN_VALID_EPOCH) {
    return "";
  }
  struct tm* utc = gmtime(&now);
  char buffer[25];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", utc);
  return String(buffer);
}

bool waitForNetworkTime(uint32_t timeoutMs) {
  time_t now = time(nullptr);
  uint32_t startedAt = millis();
  while (now < MIN_VALID_EPOCH && millis() - startedAt < timeoutMs) {
    delay(250);
    now = time(nullptr);
  }
  return now >= MIN_VALID_EPOCH;
}

String aliyunCommonParams(const char* action) {
  String params = "AccessKeyId=" + percentEncode(config.aliyunAccessKeyId);
  params += "&Action=";
  params += action;
  params += "&Format=JSON&SignatureMethod=HMAC-SHA1&SignatureNonce=";
  params += makeNonce();
  params += "&SignatureVersion=1.0&Timestamp=" + percentEncode(utcTimestamp());
  params += "&Version=";
  params += ALIYUN_API_VERSION;
  return params;
}

String aliyunRequest(const String& canonicalQuery, int& status) {
  String stringToSign = "GET&%2F&" + percentEncode(canonicalQuery);
  String signature = percentEncode(hmacSha1Base64(String(config.aliyunAccessKeySecret) + "&", stringToSign));
  String url = String(ALIYUN_API_HOST) + canonicalQuery + "&Signature=" + signature;
  return httpGetBody(url, status);
}

String aliyunFindRecordId(int& status) {
  String query = aliyunCommonParams("DescribeDomainRecords");
  query += "&DomainName=" + percentEncode(config.aliyunDomainName);
  query += "&RRKeyWord=" + percentEncode(config.aliyunRR);
  query += "&Type=" + percentEncode(config.aliyunType);
  String response = aliyunRequest(query, status);
  if (status != 200) {
    return "";
  }
  DynamicJsonDocument document(4096);
  if (deserializeJson(document, response)) {
    return "";
  }
  for (JsonObject record : document["DomainRecords"]["Record"].as<JsonArray>()) {
    if (String(record["RR"].as<const char*>()) == config.aliyunRR &&
        String(record["Type"].as<const char*>()) == config.aliyunType) {
      return record["RecordId"].as<String>();
    }
  }
  return "";
}

bool aliyunWriteRecord(const String& recordId) {
  String query = aliyunCommonParams("UpdateDomainRecord");
  query += "&RR=" + percentEncode(config.aliyunRR);
  query += "&RecordId=" + percentEncode(recordId);
  query += "&Type=" + percentEncode(config.aliyunType);
  query += "&Value=" + percentEncode(currentDdnsIp);
  int status = 0;
  String response = aliyunRequest(query, status);
  Serial.printf("阿里云 DDNS 更新状态: %d\n", status);
  return status == 200 && response.indexOf("ErrorCode") < 0;
}

bool updateAliyunDdns() {
  if (strlen(config.aliyunAccessKeyId) == 0 || strlen(config.aliyunAccessKeySecret) == 0 ||
      strlen(config.aliyunDomainName) == 0 || strlen(config.aliyunRR) == 0) {
    Serial.println("阿里云 DDNS 配置不完整");
    return false;
  }
  if (!waitForNetworkTime(5000)) {
    Serial.println("尚未获取网络时间，跳过阿里云 DDNS");
    return false;
  }
  int status = 0;
  String recordId = aliyunFindRecordId(status);
  if (recordId.length() == 0) {
    Serial.printf("阿里云未找到匹配 DNS 记录: %d\n", status);
    return false;
  }
  return aliyunWriteRecord(recordId);
}

bool updateCloudflareDdns() {
  if (strlen(config.cloudflareApiToken) == 0 || strlen(config.cloudflareZoneId) == 0 ||
      strlen(config.cloudflareRecordId) == 0 || strlen(config.ddnsHostname) == 0) {
    Serial.println("Cloudflare DDNS 配置不完整");
    return false;
  }
  String url = "https://api.cloudflare.com/client/v4/zones/";
  url += config.cloudflareZoneId;
  url += "/dns_records/";
  url += config.cloudflareRecordId;
  SecureConnection secure(url);
  HTTPClient http;
  if (!http.begin(*secure.client, url)) {
    Serial.println("Cloudflare API 无法连接");
    return false;
  }
  http.addHeader("Authorization", "Bearer " + String(config.cloudflareApiToken));
  http.addHeader("Content-Type", "application/json");
  StaticJsonDocument<512> payload;
  payload["type"] = CALLBACK_RECORD_TYPE;
  payload["name"] = config.ddnsHostname;
  payload["content"] = currentDdnsIp;
  payload["ttl"] = 120;  // Cloudflare API 文档 TTL 取值 1 或 60-86400 秒
  payload["proxied"] = false;
  String body;
  serializeJson(payload, body);
  int status = http.sendRequest("PATCH", body);
  String response = http.getString();
  http.end();
  Serial.printf("Cloudflare DDNS 更新状态: %d\n", status);
  return status == 200 && response.indexOf("\"success\":true") >= 0;
}

String tencentAuthorization(const String& payload, uint32_t timestamp) {
  const String host = DNSPOD_API_NAME;
  const String service = DNSPOD_SERVICE;
  char dateBuffer[12];
  time_t currentTime = static_cast<time_t>(timestamp);
  strftime(dateBuffer, sizeof(dateBuffer), "%Y-%m-%d", gmtime(&currentTime));
  const String date = dateBuffer;
  String canonicalHeaders = "content-type:application/json; charset=utf-8\n";
  canonicalHeaders += "host:" + host + "\n";
  String signedHeaders = "content-type;host";
  String canonicalRequest = "POST\n/\n\n" + canonicalHeaders + "\n" + signedHeaders + "\n" + sha256Hex(payload);
  String credentialScope = date + "/" + service + "/tc3_request";
  String stringToSign = "TC3-HMAC-SHA256\n" + String(timestamp) + "\n" + credentialScope + "\n" + sha256Hex(canonicalRequest);
  String secretDate = hmacSha256Hex("TC3" + String(config.tencentSecretKey), date);
  String secretService = hmacSha256Hex(secretDate, service);
  String secretSigning = hmacSha256Hex(secretService, "tc3_request");
  String signature = hmacSha256Hex(secretSigning, stringToSign);
  return "TC3-HMAC-SHA256 Credential=" + String(config.tencentSecretId) + "/" + credentialScope +
         ", SignedHeaders=" + signedHeaders + ", Signature=" + signature;
}

String tencentRequest(const String& action, const String& payload, int& status) {
  uint32_t timestamp = static_cast<uint32_t>(time(nullptr));
  SecureConnection secure(DNSPOD_API_HOST);
  HTTPClient http;
  if (!http.begin(*secure.client, DNSPOD_API_HOST)) {
    status = -1;
    return "";
  }
  http.addHeader("Content-Type", "application/json; charset=utf-8");
  http.addHeader("Host", DNSPOD_API_NAME);
  http.addHeader("X-TC-Action", action);
  http.addHeader("X-TC-Version", DNSPOD_API_VERSION);
  http.addHeader("X-TC-Timestamp", String(timestamp));
  http.addHeader("Authorization", tencentAuthorization(payload, timestamp));
  status = http.POST(payload);
  String response = http.getString();
  http.end();
  return response;
}

bool updateTencentDdns() {
  if (strlen(config.tencentSecretId) == 0 || strlen(config.tencentSecretKey) == 0 ||
      strlen(config.tencentDomain) == 0 || strlen(config.tencentSubDomain) == 0) {
    Serial.println("腾讯云 DDNS 配置不完整");
    return false;
  }
  if (!waitForNetworkTime(5000)) {
    Serial.println("尚未获取网络时间，跳过腾讯云 DDNS");
    return false;
  }
  StaticJsonDocument<384> query;
  query["Domain"] = config.tencentDomain;
  query["Subdomain"] = config.tencentSubDomain;
  query["RecordType"] = config.tencentRecordType;
  String payload;
  serializeJson(query, payload);
  int status = 0;
  String response = tencentRequest("DescribeRecordList", payload, status);
  if (status != 200) {
    Serial.printf("腾讯云查询失败: %d\n", status);
    return false;
  }
  DynamicJsonDocument document(4096);
  if (deserializeJson(document, response) || document["Response"]["Error"].is<JsonObject>()) {
    Serial.println("腾讯云响应解析或 API 返回失败");
    return false;
  }
  JsonArray records = document["Response"]["RecordList"].as<JsonArray>();
  if (records.isNull() || records.size() == 0) {
    Serial.println("腾讯云未找到匹配 DNS 记录");
    return false;
  }
  int recordId = records[0]["RecordId"] | 0;  // 只取第一条 未按记录类型二次筛选
  StaticJsonDocument<512> update;
  update["Domain"] = config.tencentDomain;
  update["RecordId"] = recordId;
  update["SubDomain"] = config.tencentSubDomain;
  update["RecordLine"] = "默认";  // DNSPod 默认线路名 中文原样发送
  update["Value"] = currentDdnsIp;
  serializeJson(update, payload);
  response = tencentRequest("ModifyRecord", payload, status);
  Serial.printf("腾讯云 DDNS 更新状态: %d\n", status);
  return status == 200 && response.indexOf("\"Error\"") < 0;
}

bool updateGenericDdns() {
  if (strlen(config.ddnsUrl) == 0) {
    return false;
  }
  String url = replacePlaceholders(config.ddnsUrl);
  SecureConnection secure(url);
  HTTPClient http;
  if (!http.begin(*secure.client, url)) {
    Serial.println("DDNS URL 无法连接");
    return false;
  }
  addCallbackHeaders(http);
  if (strlen(config.ddnsUsername) > 0) {
    http.setAuthorization(config.ddnsUsername, config.ddnsPassword);
  }
  String method = config.ddnsMethod;
  method.toUpperCase();
  String body = replacePlaceholders(config.ddnsBody);
  int status = http.sendRequest(method.c_str(), body);
  String response = http.getString();
  http.end();
  bool success = ddnsResponseOk(status, response);
  Serial.printf("通用 DDNS 状态: %d\n", status);
  return success;
}

void scheduleDdnsAttempt(bool success) {
  uint32_t delaySeconds = success ? config.ddnsIntervalSec : config.ddnsRetrySec;
  nextDdnsAttempt = millis() + delaySeconds * 1000UL;
}

bool providerSupportsRecordType() {
  if (strcmp(config.ddnsProvider, "aliyun") == 0) {
    return isCallbackRecordType(config.aliyunType);
  }
  if (strcmp(config.ddnsProvider, "dnspod") == 0) {
    return isCallbackRecordType(config.tencentRecordType);
  }
  return true;
}

}

void updateDdns() {
  if (WiFi.status() != WL_CONNECTED) {
    scheduleDdnsAttempt(false);
    return;
  }
  currentDdnsIp = fetchPublicIp();
  if (currentDdnsIp.length() == 0) {
    Serial.println("公网 IP 获取失败");
    scheduleDdnsAttempt(false);
    return;
  }
  if (!providerSupportsRecordType()) {
    Serial.println("当前记录类型不支持自动更新，已跳过写入");
    lastDdnsIp = currentDdnsIp;
    lastDdnsSync = millis();
    scheduleDdnsAttempt(true);
    return;
  }
  bool forceUpdate = lastDdnsSync == 0 || millis() - lastDdnsSync >= config.ddnsForceSec * 1000UL;
  if (currentDdnsIp == lastDdnsIp && !forceUpdate) {
    Serial.printf("公网 IP 未变化: %s\n", currentDdnsIp.c_str());
    scheduleDdnsAttempt(true);
    return;
  }
  bool success = false;
  if (strcmp(config.ddnsProvider, "aliyun") == 0) {
    success = updateAliyunDdns();
  } else if (strcmp(config.ddnsProvider, "cloudflare") == 0) {
    success = updateCloudflareDdns();
  } else if (strcmp(config.ddnsProvider, "dnspod") == 0) {
    success = updateTencentDdns();
  } else {
    success = updateGenericDdns();
  }
  if (success) {
    lastDdnsIp = currentDdnsIp;
    lastDdnsSync = millis();
    Serial.println("DDNS 同步成功");
  } else {
    Serial.println("DDNS 同步失败，稍后重试");
  }
  scheduleDdnsAttempt(success);
}
