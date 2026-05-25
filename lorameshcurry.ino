/*************************************************************
 * ESP32-C3 + DX-LR22900T22D LoRa Mesh with Auto-Relay
 * - Flooding relay with hop limit
 * - Duplicate cache to prevent loops
 * - ACK forwarding for end-to-end delivery
 * - Web interface separated into webpage.h
 *************************************************************/

#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Preferences.h>
#include <HardwareSerial.h>

// 引入獨立網頁檔案
#include "webpage.h"

// ==================== 硬體腳位 ====================
#define LORA_RX_PIN 20
#define LORA_TX_PIN 21
HardwareSerial LoRaSerial(1);

// ==================== 預設設定 ====================
#define DEFAULT_ADDRESS        1
#define DEFAULT_RETRY_INTERVAL 2000   // 重送間隔 (ms)
#define DEFAULT_MAX_RETRIES    5      // 最大重試次數
#define MAX_HOPS               3      // 最大轉發跳數
#define MAX_DUP_CACHE          100    // 重複快取大小

// ==================== 待確認訊息結構 ====================
struct PendingMessage {
  uint32_t id;
  int dst;
  String text;
  unsigned long sentAt;
  int retries;
  bool acked;
};
#define MAX_PENDING 5
PendingMessage pending[MAX_PENDING];

// ==================== 重複訊息快取 (避免重複轉發) ====================
uint32_t dupSrc[MAX_DUP_CACHE];
uint32_t dupId[MAX_DUP_CACHE];
int dupIndex = 0;

bool isDuplicate(uint32_t src, uint32_t id) {
  for (int i = 0; i < MAX_DUP_CACHE; i++) {
    if (dupSrc[i] == src && dupId[i] == id) return true;
  }
  return false;
}

void addDuplicate(uint32_t src, uint32_t id) {
  dupSrc[dupIndex] = src;
  dupId[dupIndex] = id;
  dupIndex = (dupIndex + 1) % MAX_DUP_CACHE;
}

// ==================== 轉發表 (用於 ACK 反向路徑) ====================
#define MAX_FWD_TABLE 20
uint32_t fwdMsgId[MAX_FWD_TABLE];
int fwdOriginalSrc[MAX_FWD_TABLE];
int fwdIdx = 0;

void addForwardRecord(uint32_t msgId, int src) {
  fwdMsgId[fwdIdx] = msgId;
  fwdOriginalSrc[fwdIdx] = src;
  fwdIdx = (fwdIdx + 1) % MAX_FWD_TABLE;
}

int getForwardSrc(uint32_t msgId) {
  for (int i = 0; i < MAX_FWD_TABLE; i++) {
    if (fwdMsgId[i] == msgId) return fwdOriginalSrc[i];
  }
  return -1; // not found
}

// ==================== 接收訊息緩衝 ====================
#define MAX_RX_MSGS 20
String rxMessages[MAX_RX_MSGS];
int rxMsgCount = 0;

// ==================== 全域變數 ====================
Preferences prefs;
uint32_t messageIdCounter = 0;
int ownAddress;
int retryInterval;
int maxRetries;

bool probing = false;
int probeAddr = 0;
unsigned long probeStart = 0;
#define PROBE_TIMEOUT 2000

String apSSID;
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// ==================== LoRa 初始化 ====================
void initLoRaModule() {
  LoRaSerial.begin(9600, SERIAL_8N1, LORA_RX_PIN, LORA_TX_PIN);
  LoRaSerial.setTimeout(50);
  delay(100);
  // 可在此加入 AT 指令設定頻道、功率等（選擇性）
}

// ==================== 訊息建構函式 ====================
String buildMessage(int dst, const String& text, uint32_t id, int hop = 0) {
  return "SRC=" + String(ownAddress) + ",DST=" + String(dst) +
         ",MSG=" + text + ",ID=" + String(id) + ",HOP=" + String(hop);
}

String buildACK(int dst, uint32_t ackId, int hop = 0) {
  return "SRC=" + String(ownAddress) + ",DST=" + String(dst) +
         ",ACK=" + String(ackId) + ",HOP=" + String(hop);
}

String buildProbe(int addr) {
  return "PROBE=ADDR:" + String(addr) + ",FROM:" + String(ownAddress);
}

void sendLoRa(const String& payload) {
  LoRaSerial.println(payload);
}

// ==================== 待確認訊息管理 ====================
int findPendingSlot() {
  for (int i = 0; i < MAX_PENDING; i++) {
    if (pending[i].text.length() == 0 && !pending[i].acked) return i;
  }
  return -1;
}

bool sendMessage(int dst, const String& text) {
  int slot = findPendingSlot();
  if (slot < 0) return false;
  uint32_t id = messageIdCounter++;
  String payload = buildMessage(dst, text, id, 0);
  sendLoRa(payload);

  pending[slot].id = id;
  pending[slot].dst = dst;
  pending[slot].text = text;
  pending[slot].sentAt = millis();
  pending[slot].retries = 0;
  pending[slot].acked = false;
  return true;
}

// ==================== 轉發訊息 (中繼) ====================
void forwardMessage(const String& originalLine, int hop) {
  // 直接重新廣播原始字串，但修改 HOP 欄位
  String newLine = originalLine;
  newLine.replace(",HOP=" + String(hop-1), ",HOP=" + String(hop));
  sendLoRa(newLine);
}

// ==================== 訊息處理與中繼邏輯 ====================
void processPacket(const String& line) {
  // 拆解通用欄位
  int srcPos = line.indexOf("SRC=");
  int dstPos = line.indexOf("DST=");
  int idPos  = line.indexOf("ID=");
  int hopPos = line.indexOf("HOP=");

  if (srcPos == -1 || dstPos == -1 || idPos == -1 || hopPos == -1) return;

  int src = line.substring(srcPos+4, line.indexOf(',', srcPos)).toInt();
  int dst = line.substring(dstPos+4, line.indexOf(',', dstPos)).toInt();
  uint32_t id = line.substring(idPos+3, line.indexOf(',', idPos)).toInt();
  int hop = line.substring(hopPos+4).toInt();

  // 如果 HOP 已超過上限，丟棄
  if (hop > MAX_HOPS) return;

  // 檢查是否為重複封包（避免轉發迴圈）
  if (isDuplicate(src, id)) return;
  addDuplicate(src, id);

  // 判斷封包類型
  if (line.indexOf("ACK=") != -1) {
    // --- ACK 處理 ---
    int ackPos = line.indexOf("ACK=");
    uint32_t ackId = line.substring(ackPos+4, line.indexOf(',', ackPos)).toInt();

    if (dst == ownAddress) {
      // 這是給我的 ACK，清除待確認訊息
      for (int i = 0; i < MAX_PENDING; i++) {
        if (pending[i].id == ackId && !pending[i].acked && pending[i].text.length() > 0) {
          pending[i].acked = true;
          ws.textAll("ACK:" + String(ackId));
          pending[i].text = ""; // 釋放槽位
          break;
        }
      }
    } else {
      // ACK 需要被轉發：查詢轉發表，知道該回傳給誰
      int originalSrc = getForwardSrc(ackId);
      if (originalSrc != -1 && hop < MAX_HOPS) {
        // 修改 ACK 的 DST 為原始來源，遞增 HOP 後轉發
        String newLine = line;
        newLine.replace("DST=" + String(dst), "DST=" + String(originalSrc));
        newLine.replace(",HOP=" + String(hop), ",HOP=" + String(hop+1));
        sendLoRa(newLine);
      }
    }
  }
  else if (line.indexOf("MSG=") != -1) {
    // --- 資料訊息處理 ---
    int msgPos = line.indexOf("MSG=");
    String msg = line.substring(msgPos+4, line.indexOf(',', msgPos));

    if (dst == ownAddress || dst == 0) {
      // 給我的訊息（或廣播）
      String entry = "From " + String(src) + ": " + msg + " (ID:" + String(id) + ")";
      rxMessages[rxMsgCount % MAX_RX_MSGS] = entry;
      rxMsgCount++;
      ws.textAll("MSG:" + entry);

      // 單播時回傳 ACK
      if (dst != 0) {
        String ack = buildACK(src, id, 0);
        sendLoRa(ack);
      }
    }
    else {
      // 不是給我的：若 HOP 還有剩，就轉發
      if (hop < MAX_HOPS) {
        // 記錄轉發資訊，以便稍後轉送 ACK
        addForwardRecord(id, src);
        forwardMessage(line, hop + 1);
      }
    }
  }
  // PROBE 與 CONFLICT 處理另寫於 parseLoRaInput
}

// ==================== 從 LoRa 接收字串並分派 ====================
void parseLoRaInput(const String& line) {
  // 先處理 PROBE / CONFLICT（不帶 HOP 欄位）
  if (line.startsWith("PROBE=")) {
    int addrPos = line.indexOf("ADDR:");
    int fromPos = line.indexOf("FROM:");
    if (addrPos != -1 && fromPos != -1) {
      int addr = line.substring(addrPos+5, line.indexOf(',', addrPos)).toInt();
      int from = line.substring(fromPos+5).toInt();
      // 如果我們正在使用該位址，回應衝突
      if (addr == ownAddress) {
        String conflict = "CONFLICT=ADDR:" + String(addr) + ",FROM:" + String(ownAddress);
        sendLoRa(conflict);
      }
    }
    return;
  }

  if (line.startsWith("CONFLICT=")) {
    int addrPos = line.indexOf("ADDR:");
    int fromPos = line.indexOf("FROM:");
    if (addrPos != -1 && fromPos != -1 && probing) {
      int addr = line.substring(addrPos+5, line.indexOf(',', addrPos)).toInt();
      if (addr == probeAddr) {
        probing = false;
        ws.textAll("CONFLICT:" + String(addr));
      }
    }
    return;
  }

  // 一般帶有 SRC/DST/ID/HOP 的封包
  if (line.indexOf("SRC=") != -1 && line.indexOf("DST=") != -1 && line.indexOf("ID=") != -1 && line.indexOf("HOP=") != -1) {
    processPacket(line);
  }
}

// ==================== 重送管理 ====================
void handleRetries() {
  unsigned long now = millis();
  for (int i = 0; i < MAX_PENDING; i++) {
    if (pending[i].text.length() > 0 && !pending[i].acked) {
      if (now - pending[i].sentAt >= (unsigned long)retryInterval) {
        if (pending[i].retries < maxRetries) {
          String payload = buildMessage(pending[i].dst, pending[i].text, pending[i].id, 0);
          sendLoRa(payload);
          pending[i].sentAt = now;
          pending[i].retries++;
        } else {
          ws.textAll("FAIL:" + String(pending[i].id));
          pending[i].text = "";
        }
      }
    }
  }
}

// ==================== 網頁伺服器設定 ====================
void onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
                      AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    client->text("ADDR:" + String(ownAddress));
    for (int i = max(0, rxMsgCount - MAX_RX_MSGS); i < rxMsgCount; i++) {
      int idx = i % MAX_RX_MSGS;
      client->text("MSG:" + rxMessages[idx]);
    }
  } else if (type == WS_EVT_DATA) {
    String msg = String((char*)data).substring(0, len);
    if (msg.startsWith("SEND:")) {
      int sep1 = msg.indexOf(':', 5);
      int dst = msg.substring(5, sep1).toInt();
      String text = msg.substring(sep1 + 1);
      if (text.length() > 0) {
        bool sent = sendMessage(dst, text);
        if (!sent) client->text("FAIL:queue full");
      }
    } else if (msg.startsWith("SETADDR:")) {
      int newAddr = msg.substring(8).toInt();
      if (newAddr < 1 || newAddr > 254) {
        client->text("CONFLICT:invalid");
      } else if (newAddr == ownAddress) {
        client->text("ADDR:" + String(ownAddress));
      } else {
        probing = true;
        probeAddr = newAddr;
        probeStart = millis();
        sendLoRa(buildProbe(newAddr));
      }
    } else if (msg.startsWith("SETRETRY:")) {
      int val = msg.substring(9).toInt();
      if (val >= 500 && val <= 10000) {
        retryInterval = val;
        prefs.putInt("retryInt", val);
      }
    } else if (msg.startsWith("SETMAXRET:")) {
      int val = msg.substring(10).toInt();
      if (val >= 1 && val <= 20) {
        maxRetries = val;
        prefs.putInt("maxRetries", val);
      }
    }
  }
}

void setupWebServer() {
  apSSID = "LoRaMesh_" + String(ownAddress);
  WiFi.softAP(apSSID.c_str(), "12345678");
  Serial.print("AP started. SSID: ");
  Serial.println(apSSID);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  ws.onEvent(onWebSocketEvent);
  server.addHandler(&ws);

  // 使用獨立網頁檔案中的 HTML
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
    request->send_P(200, "text/html", index_html);
  });

  server.begin();
}

// ==================== 主程式進入點 ====================
void setup() {
  Serial.begin(115200);
  delay(3000);

  prefs.begin("lora_mesh", false);
  ownAddress   = prefs.getInt("addr", DEFAULT_ADDRESS);
  retryInterval = prefs.getInt("retryInt", DEFAULT_RETRY_INTERVAL);
  maxRetries   = prefs.getInt("maxRetries", DEFAULT_MAX_RETRIES);
  messageIdCounter = random(1, 10000);
  prefs.end();
  setupWebServer();
  delay(1000);
  initLoRaModule();
  Serial.println("Setup done. LoRa and AP should be running.");
  Serial.print("AP SSID: ");
  Serial.println(apSSID);
  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());
}

void loop() {
  while (LoRaSerial.available()) {
    String line = LoRaSerial.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      parseLoRaInput(line);
    }
  }

  handleRetries();

  if (probing && (millis() - probeStart > PROBE_TIMEOUT)) {
    probing = false;
    ownAddress = probeAddr;
    prefs.begin("lora_mesh", false);
    prefs.putInt("addr", ownAddress);
    prefs.end();
    ws.textAll("ADDR:" + String(ownAddress));
    WiFi.softAPdisconnect(true);
    apSSID = "LoRaMesh_" + String(ownAddress);
    WiFi.softAP(apSSID.c_str(), "12345678");
  }

  ws.cleanupClients();
}