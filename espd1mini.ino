#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <DNSServer.h>
#include <ESP8266WebServer.h>
#include <WiFiManager.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <LittleFS.h>
#include <ArduinoJson.h>

#define PCF8574_ADDR 0x20
#define CC320_PORT   30313

struct ChannelConfig {
  int  mode;          // MD
  int  trigger;       // IP (0=IP0, 1-8=IP1-IP8, 9-16=OP1-OP8)
  int  gate;          // GT (0=yok, 1-8=IP1-IP8, 9-16=OP1-OP8)
  int  flags;         // Sayisal bayrak degeri
  char delay_str[16]; // DL (ornek: "100.00ms")
  char width_str[16]; // PL (ornek: "10.00ms")
};

ChannelConfig channels[8];
char cc320_serial[16]  = "---";
char cc320_hw[16]      = "---"; // Donanim versiyonu (orn: HW001)
char cc320_sw[16]      = "---"; // Yazilim versiyonu (orn: V026)
int  encoderMode       = 0;   // RE0=Kapali, RE1=TekFaz, RE2=Quadrature
char triggerPeriodStr[16] = "---";  // Dahili tetik periyodu (ST ilk satiri)

char cc320_ip[16]      = "192.168.1.100";
char ip_history[3][16] = {"", "", ""};

WiFiClient    cc320Client;
unsigned long lastHeartbeat    = 0;
unsigned long heartbeatSentAt  = 0;
bool          waitingHeartbeat = false;
bool          cc320Connected   = false;

// Sag ust durum gostergesi (WiFi dBm + [G] kutusu)
unsigned long lastRssiCheck   = 0;
int           cachedRssi      = -100;
bool          cachedWifiOK    = false;
int           lastDrawnRssi   = 999;
bool          lastDrawnWifiOK = false;
bool          lastDrawnCC320  = false;

// Durum LED'i (LED_BUILTIN = GPIO2 / D4, Active-LOW: LOW=Yanik, HIGH=Sonuk)
bool          apPortalActive  = false;
int           ledErrorSteps   = 0;
unsigned long lastLedToggle   = 0;
bool          ledIsOn         = false;

// Wi-Fi Baglanti Tani (Serial Monitor'e kesin kopma/hata nedenini yazar)
WiFiEventHandler wifiConnectedHandler;
WiFiEventHandler wifiGotIpHandler;
WiFiEventHandler wifiDisconnectHandler;
int              lastWifiDisconnectReason = 0;

U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

//  Config: LittleFS + JSON 
void addToHistory(const char* ip) {
  for (int i = 0; i < 3; i++) {
    if (strcmp(ip_history[i], ip) == 0) return;
  }
  strlcpy(ip_history[2], ip_history[1], 16);
  strlcpy(ip_history[1], ip_history[0], 16);
  strlcpy(ip_history[0], ip, 16);
}

void saveConfig() {
  StaticJsonDocument<256> doc;
  doc["cc320_ip"] = cc320_ip;
  JsonArray hist = doc.createNestedArray("history");
  for (int i = 0; i < 3; i++) {
    if (strlen(ip_history[i]) > 0) hist.add(ip_history[i]);
  }
  File f = LittleFS.open("/config.json", "w");
  if (f) { 
    serializeJson(doc, f); 
    f.close(); 
    Serial.println("Config kaydedildi.");
  }
}

void loadConfig() {
  if (!LittleFS.exists("/config.json")) return;
  File f = LittleFS.open("/config.json", "r");
  if (!f) return;
  StaticJsonDocument<256> doc;
  if (!deserializeJson(doc, f)) {
    strlcpy(cc320_ip, doc["cc320_ip"] | "192.168.1.100", sizeof(cc320_ip));
    JsonArray hist = doc["history"].as<JsonArray>();
    int idx = 0;
    for (JsonVariant v : hist) {
      if (idx >= 3) break;
      strlcpy(ip_history[idx++], v.as<const char*>(), 16);
    }
  }
  f.close();
}

//  Keypad (Debounce & Sekmesiz) 
const char keymap[4][4] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};

char scanKeypadRaw() {
  for (int row = 0; row < 4; row++) {
    uint8_t out = 0xFF & ~(1 << row);
    Wire.beginTransmission(PCF8574_ADDR);
    Wire.write(out);
    Wire.endTransmission();
    delayMicroseconds(200);

    Wire.requestFrom(PCF8574_ADDR, 1);
    if (Wire.available()) {
      uint8_t val = Wire.read();
      for (int col = 0; col < 4; col++) {
        if (!(val & (1 << (col + 4)))) {
          Wire.beginTransmission(PCF8574_ADDR);
          Wire.write(0xFF);
          Wire.endTransmission();
          return keymap[row][col];
        }
      }
    }
  }
  Wire.beginTransmission(PCF8574_ADDR);
  Wire.write(0xFF);
  Wire.endTransmission();
  return 0;
}

// Kenar Tetiklemeli (Edge-triggered)
char readKey() {
  static char lastKey = 0;
  static unsigned long lastDebounce = 0;
  char cur = scanKeypadRaw();

  if (cur != lastKey) {
    if (millis() - lastDebounce > 35) {
      lastKey = cur;
      lastDebounce = millis();
      if (cur != 0) {
        return cur;
      }
    }
  }
  return 0;
}

//  OLED Yardimcilari 
void drawStatus(const char* line1, const char* line2, bool showBack = false) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB08_tr);
  u8g2.drawFrame(0, 0, 128, 64);
  u8g2.drawStr(10, 20, line1);
  u8g2.drawStr(10, 38, line2);
  if (showBack) {
    u8g2.setFont(u8g2_font_4x6_tr);
    u8g2.drawStr(2, 62, "*:Geri");
  }
  u8g2.sendBuffer();
}

//  Bekleyen Heartbeat Yanitini Temizle (aktif komut gondermeden once)
void clearPendingHeartbeat() {
  if (waitingHeartbeat) {
    unsigned long s = millis();
    while (millis() - s < 120 && !cc320Client.available()) delay(2);
    while (cc320Client.available()) cc320Client.read();
    waitingHeartbeat = false;
  }
  lastHeartbeat = millis();
}

//  Durum LED'i Kontrolu (Non-blocking, millis() tabanli)
void setLed(bool on) {
  ledIsOn = on;
  digitalWrite(LED_BUILTIN, on ? LOW : HIGH); // Active-LOW (LOW=Yanik, HIGH=Sonuk)
}

void triggerLedErrorFlash() {
  ledErrorSteps = 6; // 3 kez hizli yan-son (6 yarim-periyot)
  lastLedToggle = millis();
  setLed(true);
}

void updateStatusLed() {
  unsigned long now = millis();

  // 1) GARDASOFT_AP kurulum modu -> Sabit yanik
  if (apPortalActive) {
    if (!ledIsOn) setLed(true);
    return;
  }

  // 2) Komut / iletisim hatasi -> 3 kez hizli flas (100 ms)
  if (ledErrorSteps > 0) {
    if (now - lastLedToggle >= 100) {
      lastLedToggle = now;
      ledErrorSteps--;
      if (ledErrorSteps > 0) {
        setLed(!ledIsOn);
      } else {
        setLed(false);
      }
    }
    return;
  }

  // 3) Wi-Fi kopuk -> Hizli yanip sonme (150 ms)
  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastLedToggle >= 150) {
      lastLedToggle = now;
      setLed(!ledIsOn);
    }
    return;
  }

  // 4) Wi-Fi var, Gardasoft kopuk -> Yavas yanip sonme (700 ms)
  if (!cc320Connected) {
    if (now - lastLedToggle >= 700) {
      lastLedToggle = now;
      setLed(!ledIsOn);
    }
    return;
  }

  // 5) Her sey normal (Wi-Fi + CC320 bagli) -> Sonuk
  if (ledIsOn) setLed(false);
}

void delayWithLed(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    updateStatusLed();
    delay(10);
  }
}

//  Heartbeat (Bloklamayan, Yanit Takipli)
void heartbeat() {
  updateStatusLed();

  if (WiFi.status() != WL_CONNECTED) {
    cc320Connected   = false;
    waitingHeartbeat = false;
    if (cc320Client.connected()) cc320Client.stop();
    return;
  }

  if (cc320Connected && !cc320Client.connected()) {
    cc320Connected   = false;
    waitingHeartbeat = false;
    Serial.println("[Heartbeat] TCP soketi kapandi!");
    return;
  }

  if (waitingHeartbeat) {
    if (cc320Client.available() > 0) {
      while (cc320Client.available()) cc320Client.read();
      waitingHeartbeat = false;
      cc320Connected   = true;
      lastHeartbeat    = millis();
    } else if (millis() - heartbeatSentAt > 2000) {
      cc320Connected   = false;
      waitingHeartbeat = false;
      cc320Client.stop();
      Serial.println("[Heartbeat] CC320 yanit vermedi - baglanti koptu!");
    }
    return;
  }

  if (cc320Connected && millis() - lastHeartbeat > 5000) {
    while (cc320Client.available()) cc320Client.read();
    cc320Client.print("VR\r");
    heartbeatSentAt  = millis();
    lastHeartbeat    = millis();
    waitingHeartbeat = true;
    Serial.println("Heartbeat: VR gonderildi");
  }
}

//  Sag Ust Durum Gostergesi (4x6 font: WiFi dBm + [G] kutusu)
void refreshStatusCache(bool force) {
  bool wifiNow = (WiFi.status() == WL_CONNECTED);
  cachedWifiOK = wifiNow;
  if (wifiNow && (force || lastRssiCheck == 0 || millis() - lastRssiCheck >= 1000)) {
    cachedRssi    = WiFi.RSSI();
    lastRssiCheck = millis();
  }
}

void drawStatusIcons() {
  // Sadece sag ust bolgeyi (x=100..127, y=0..10) RAM tamponunda temizle
  u8g2.setDrawColor(0);
  u8g2.drawBox(100, 0, 28, 11);
  u8g2.setDrawColor(1);

  u8g2.setFont(u8g2_font_4x6_tr);

  // 1) WiFi dBm (orn: -62) veya kopuksa ustu cizili ---
  if (cachedWifiOK) {
    String rssiStr = String(cachedRssi);
    int rx = 118 - (int)rssiStr.length() * 4;
    if (rx < 100) rx = 100;
    u8g2.drawStr(rx, 8, rssiStr.c_str());
  } else {
    u8g2.drawStr(105, 8, "---");
    u8g2.drawLine(104, 9, 117, 1);
  }

  // 2) Gardasoft tek [G] kutusu (bagli = dolu, kopuk = bos cerceve)
  if (cc320Connected) {
    u8g2.drawBox(120, 1, 8, 9);
    u8g2.setDrawColor(0);
    u8g2.drawStr(122, 8, "G");
    u8g2.setDrawColor(1);
  } else {
    u8g2.drawFrame(120, 1, 8, 9);
    u8g2.drawStr(122, 8, "G");
  }

  lastDrawnWifiOK = cachedWifiOK;
  lastDrawnRssi   = cachedRssi;
  lastDrawnCC320  = cc320Connected;
}

void drawHeader(const char* title, int lineY) {
  u8g2.setFont(u8g2_font_7x13B_tr);
  int textY = (lineY <= 12) ? 10 : (lineY - 2);
  String tStr = String(title);
  if (tStr.length() > 13) tStr = tStr.substring(0, 13);
  u8g2.drawStr(2, textY, tStr.c_str());
  refreshStatusCache(false);
  drawStatusIcons();
  u8g2.drawHLine(0, lineY, 128);
}

void drawHeader(const char* title) {
  drawHeader(title, 13);
}

// Sadece sag ust durum alanini (tile x=12..15, y=0..1 => 96..127, 0..15) kismi guncelle
void updateStatusCorner() {
  heartbeat();
  refreshStatusCache(false);

  bool changed = (cachedWifiOK != lastDrawnWifiOK) ||
                 (cc320Connected != lastDrawnCC320) ||
                 (cachedWifiOK && cachedRssi != lastDrawnRssi);

  if (changed) {
    drawStatusIcons();
    u8g2.updateDisplayArea(12, 0, 4, 2);
  }
}

void waitForBack() {
  while (scanKeypadRaw() != 0) {
    heartbeat();
    delay(10);
  }
  while (true) {
    heartbeat();
    char k = readKey();
    if (k == '*') return;
    delay(15);
  }
}

//  CC320 TCP Yanit Okuyucu 
String readCC320Response(unsigned long timeoutMs = 1500) {
  String response = "";
  unsigned long start = millis();
  while (millis() - start < timeoutMs) {
    while (cc320Client.available()) {
      char c = cc320Client.read();
      response += c;
      if (c == '>') return response;
    }
    if (response.length() > 0) {
      delay(30);
      if (!cc320Client.available()) {
        return response;
      }
    }
    delay(2);
  }
  return response;
}

//  CC320'ye Komut Gonderme ve EEPROM'a Kaydetme 
bool sendCC320Command(const String& cmd) {
  if (WiFi.status() != WL_CONNECTED || !cc320Client.connected()) {
    cc320Connected = false;
    triggerLedErrorFlash();
    return false;
  }
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();

  cc320Client.print(cmd + "\r");
  String resp = readCC320Response(1500);
  Serial.print("[KOMUT] "); Serial.print(cmd); Serial.print(" -> [YANIT] "); Serial.println(resp);

  if (resp.length() == 0 && !cc320Client.connected()) {
    cc320Connected = false;
    triggerLedErrorFlash();
    return false;
  }
  if (resp.length() > 0) {
    lastHeartbeat  = millis();
    cc320Connected = true;
  }
  if (resp.indexOf("Err") != -1) {
    Serial.println("HATA: Komut CC320 tarafindan reddedildi!");
    triggerLedErrorFlash();
    return false;
  }
  return true;
}

void saveToCC320EEPROM() {
  sendCC320Command("AW");
  Serial.println(">> AW komutu gonderildi: Ayarlar CC320 EEPROM'una kalici kaydedildi.");
}

void parseVersionInfo(const String& text) {
  // Ornek: "VRCC320(HW001) V026" veya "(HW001) V026, serial number 215413"
  int hwIdx = text.indexOf("HW");
  if (hwIdx != -1) {
    int end = hwIdx + 2;
    while (end < (int)text.length() && (isDigit(text[end]) || text[end] == '.')) end++;
    if (end > hwIdx + 2) {
      strlcpy(cc320_hw, text.substring(hwIdx, end).c_str(), sizeof(cc320_hw));
    }
  }
  int searchStart = 0;
  if (text.startsWith("VR")) searchStart = 2;
  for (int i = searchStart; i < (int)text.length() - 1; i++) {
    if ((text[i] == 'V' || text[i] == 'v') && isDigit(text[i + 1])) {
      int end = i + 1;
      while (end < (int)text.length() && (isDigit(text[end]) || text[end] == '.')) end++;
      String sw = "V" + text.substring(i + 1, end);
      strlcpy(cc320_sw, sw.c_str(), sizeof(cc320_sw));
      break;
    }
  }
}

void fetchSerialNumber(const char* ip) {
  strlcpy(cc320_serial, "---", sizeof(cc320_serial));

  WiFiClient http;
  http.setTimeout(1200);
  if (http.connect(ip, 80)) {
    http.print("GET / HTTP/1.0\r\nHost: ");
    http.print(ip);
    http.print("\r\nConnection: close\r\n\r\n");

    unsigned long start = millis();
    String buffer = "";
    while (http.connected() && millis() - start < 1800) {
      while (http.available()) {
        char c = http.read();
        buffer += c;
        if (buffer.length() > 500) {
          buffer = buffer.substring(buffer.length() - 200);
        }
        int idx = buffer.indexOf("serial number");
        if (idx != -1 && buffer.length() >= idx + 22) {
          int digitStart = idx + 13;
          while (digitStart < buffer.length() && !isDigit(buffer[digitStart])) digitStart++;
          int digitEnd = digitStart;
          while (digitEnd < buffer.length() && isDigit(buffer[digitEnd])) digitEnd++;
          if (digitEnd > digitStart) {
            String sn = buffer.substring(digitStart, digitEnd);
            sn.trim();
            strlcpy(cc320_serial, sn.c_str(), sizeof(cc320_serial));
            if (strcmp(cc320_hw, "---") == 0 || strcmp(cc320_sw, "---") == 0) {
              parseVersionInfo(buffer);
            }
            Serial.print("Seri Numarasi (HTTP): "); Serial.println(cc320_serial);
            http.stop();
            return;
          }
        }
      }
    }
    http.stop();
  }

  WiFiUDP udp;
  udp.begin(30310);
  udp.beginPacket(ip, 30311);
  udp.write("Gardasoft Search");
  udp.endPacket();

  unsigned long startUdp = millis();
  while (millis() - startUdp < 1200) {
    int packetSize = udp.parsePacket();
    if (packetSize > 0) {
      char packetBuffer[128];
      int len = udp.read(packetBuffer, sizeof(packetBuffer) - 1);
      if (len > 0) {
        packetBuffer[len] = '\0';
        String reply = String(packetBuffer);
        int p1 = reply.indexOf(',');
        if (p1 != -1) {
          int p2 = reply.indexOf(',', p1 + 1);
          if (p2 != -1) {
            int p3 = reply.indexOf(',', p2 + 1);
            if (p3 != -1) {
              String sn = reply.substring(p2 + 1, p3);
              sn.trim();
              strlcpy(cc320_serial, sn.c_str(), sizeof(cc320_serial));
              Serial.print("Seri Numarasi (UDP): "); Serial.println(cc320_serial);
              udp.stop();
              return;
            }
          }
        }
      }
    }
    delay(10);
  }
  udp.stop();
}

//  Parametre Ayiklayici 
String extractParam(const String& line, const String& key) {
  int idx = line.indexOf(key);
  if (idx == -1) return "";
  idx += key.length();
  while (idx < line.length() && (line[idx] == ' ' || line[idx] == '=')) idx++;
  int end = line.indexOf(',', idx);
  if (end == -1) end = line.indexOf('\r', idx);
  if (end == -1) end = line.indexOf('\n', idx);
  if (end == -1) end = line.indexOf('>', idx);
  if (end == -1) end = line.length();
  String val = line.substring(idx, end);
  val.trim();
  return val;
}

int parseFlags(const String& line) {
  // Sadece bayrak bolumunde ara: son virgul ile '>' arasindaki kisim
  // Ornek: "OP1: MD=2, IP=1, GT=0, DL=10.00ms, PL=5.00ms, IOGEFR>"
  int fl = 0;
  int lastComma = line.lastIndexOf(',');
  int gtPos     = line.indexOf('>');
  if (lastComma == -1) return fl; // Gecersiz yanit

  String flagSection;
  if (gtPos != -1 && gtPos > lastComma) {
    flagSection = line.substring(lastComma + 1, gtPos);
  } else {
    flagSection = line.substring(lastComma + 1);
  }
  flagSection.trim();
  Serial.print("[FLAGS] Bayrak bolumu: '"); Serial.print(flagSection); Serial.println("'");

  if (flagSection.indexOf('I') != -1) fl += 1;
  if (flagSection.indexOf('O') != -1) fl += 2;
  if (flagSection.indexOf('G') != -1) fl += 4;
  if (flagSection.indexOf('E') != -1) fl += 8;
  if (flagSection.indexOf('F') != -1) fl += 16;
  if (flagSection.indexOf('R') != -1) fl += 32;
  if (flagSection.indexOf('P') != -1) fl += 64;
  return fl;
}

//  Gosterim Yardimcilari
// "100.00ms" / "8.000ms" -> "100ms" / "8ms", "0.100s" -> "0.1s"
String shortVal(const char* s) {
  String v = String(s);
  int u = 0;
  while (u < (int)v.length() && (isDigit(v[u]) || v[u] == '.')) u++;
  String num  = v.substring(0, u);
  String unit = v.substring(u);
  if (num.indexOf('.') != -1) {
    while (num.endsWith("0")) num.remove(num.length() - 1);
    if (num.endsWith(".")) num.remove(num.length() - 1);
  }
  return num + unit;
}

// Bayraklari yan yana ciz: I O G E F R P. Aktif olanin arka plani dolu
void drawFlags(int flags, int y) {
  const char letters[7] = {'I', 'O', 'G', 'E', 'F', 'R', 'P'};
  const int  bits[7]    = {1, 2, 4, 8, 16, 32, 64};
  u8g2.setFont(u8g2_font_6x10_tr);
  for (int i = 0; i < 7; i++) {
    int x = 4 + i * 17;
    char s[2] = { letters[i], 0 };
    if (flags & bits[i]) {
      u8g2.drawBox(x, y, 15, 10);
      u8g2.setDrawColor(0);
      u8g2.drawStr(x + 5, y + 8, s);
      u8g2.setDrawColor(1);
    } else {
      u8g2.drawFrame(x, y, 15, 10);
      u8g2.drawStr(x + 5, y + 8, s);
    }
  }
}

// "1.000s" / "40.000ms" -> ms cinsinden sade metin ("1000", "40")
String periodToMsText(const char* s) {
  String v = String(s);
  int u = 0;
  while (u < (int)v.length() && (isDigit(v[u]) || v[u] == '.')) u++;
  if (u == 0) return "";
  float n = v.substring(0, u).toFloat();
  String unit = v.substring(u);
  unit.trim();
  unit.toLowerCase();
  if (unit == "s") n *= 1000.0;
  else if (unit == "us") n /= 1000.0;
  String out = String(n, 3);
  while (out.endsWith("0")) out.remove(out.length() - 1);
  if (out.endsWith(".")) out.remove(out.length() - 1);
  return out;
}

//  Mod ve Tetik Ismi Yardimcilari 
const char* getModeName(int mode) {
  switch (mode) {
    case 0:  return "Kapali";
    case 1:  return "Acik";
    case 2:  return "Pulse TT";
    case 3:  return "Pulse TE";
    case 4:  return "Pulse ET";
    case 5:  return "Pulse EE";
    case 6:  return "Div Trig";
    case 7:  return "Div Enc";
    case 8:  return "Burst T";
    case 10: return "Buffer T";
    case 11: return "Buffer E";
    case 12: return "Burst E";
    case 13: return "Counter";
    case 14: return "MinPulse";
    case 15: return "MaxPulse";
    case 16: return "D-Latch";
    case 17: return "RS-Latch";
    default: return "Diger";
  }
}

// Tetik Kaynagi Donusumu (0=IP0, 1-8=IP1-IP8, 9-16 -> OP1-OP8 [-8 Kurali])
String getTriggerName(int ip) {
  if (ip == 0) return "IP0 (Dahili)";
  if (ip >= 1 && ip <= 8) return "IP" + String(ip);
  if (ip >= 9 && ip <= 16) return "OP" + String(ip - 8); // 9-8 = OP1, 12-8 = OP4
  if (ip >= 17 && ip <= 24) return "OP" + String(ip - 8) + " (Sanal)";
  return "-";
}

//  Tek Bir Kanali Guncel Olarak Tekrar Oku (STc) 
void refreshChannel(int ch) {
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("ST" + String(ch) + "\r");
  String chResp = readCC320Response(1500);

  int idx = ch - 1;
  channels[idx].mode    = extractParam(chResp, "MD").toInt();
  channels[idx].trigger = extractParam(chResp, "IP").toInt();
  channels[idx].gate    = extractParam(chResp, "GT").toInt();
  channels[idx].flags   = parseFlags(chResp);

  String dl = extractParam(chResp, "DL");
  if (dl.length() > 0) strlcpy(channels[idx].delay_str, dl.c_str(), sizeof(channels[idx].delay_str));
  else strlcpy(channels[idx].delay_str, "0ms", sizeof(channels[idx].delay_str));

  String pl = extractParam(chResp, "PL");
  if (pl.length() > 0) strlcpy(channels[idx].width_str, pl.c_str(), sizeof(channels[idx].width_str));
  else strlcpy(channels[idx].width_str, "0ms", sizeof(channels[idx].width_str));
}

//  Genel Ayarlar: ST ilk satiri ("No encoder, trigger period = 1.000s")
void readGeneralSettings() {
  // Encoder modunu ST komutundan belirle (RE tek basina Err4 verir)
  clearPendingHeartbeat();
  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("ST\r");
  String stAll = readCC320Response(1000);

  if (stAll.indexOf("1-wire") != -1 || stAll.indexOf("1 wire") != -1 || stAll.indexOf("RE1") != -1) {
    encoderMode = 1;
  } else if (stAll.indexOf("2-wire") != -1 || stAll.indexOf("quad") != -1 || stAll.indexOf("RE2") != -1) {
    encoderMode = 2;
  } else {
    encoderMode = 0;
  }

  // Dahili tetik periyodu
  strlcpy(triggerPeriodStr, "---", sizeof(triggerPeriodStr));
  int pIdx = stAll.indexOf("period");
  if (pIdx != -1) {
    int eq = stAll.indexOf('=', pIdx);
    if (eq != -1) {
      int endCR = stAll.indexOf('\r', eq);
      int endLF = stAll.indexOf('\n', eq);
      int end = endCR;
      if (end == -1 || (endLF != -1 && endLF < end)) end = endLF;
      if (end == -1) end = stAll.indexOf('>', eq);
      if (end == -1) end = stAll.length();
      String p = stAll.substring(eq + 1, end);
      p.trim();
      if (p.length() > 0) strlcpy(triggerPeriodStr, p.c_str(), sizeof(triggerPeriodStr));
    }
  }
  Serial.printf("[ST Genel Ayarlar]: RE%d | Tetik periyodu: %s\n", encoderMode, triggerPeriodStr);
  Serial.println("==========================================\n");
}

//  Versiyon ve 8 Kanal Bilgisini TEK TEK Cekme 
bool fetchCC320Data() {
  Serial.println("\n==========================================");
  Serial.println("  GARDASOFT CC320 VERILERI CEKILIYOR...");
  Serial.println("==========================================");
  drawStatus("Veriler Aliniyor", "Lutfen Bekleyin...");

  strlcpy(cc320_hw, "---", sizeof(cc320_hw));
  strlcpy(cc320_sw, "---", sizeof(cc320_sw));

  while (cc320Client.available()) cc320Client.read();
  cc320Client.print("VR\r");
  String vrResp = readCC320Response(1500);
  vrResp.replace(">", "");
  vrResp.replace("\r", "");
  vrResp.replace("\n", "");
  vrResp.trim();
  Serial.print("[VR] Ham Yanit       : "); Serial.println(vrResp);
  if (vrResp.length() > 0) {
    parseVersionInfo(vrResp);
  }

  fetchSerialNumber(cc320_ip);

  // Hem VR hem HTTP'den SW bulunamadiysa ve VR sadece sayi donduyse (orn: "026")
  if (strcmp(cc320_sw, "---") == 0 && vrResp.length() > 0) {
    String clean = vrResp;
    if (clean.startsWith("VR")) clean = clean.substring(2);
    clean.trim();
    if (clean.length() > 0 && isDigit(clean[0])) {
      String sw = "V" + clean;
      strlcpy(cc320_sw, sw.c_str(), sizeof(cc320_sw));
    }
  }

  Serial.print("[HW] Donanim Surumu  : "); Serial.println(cc320_hw);
  Serial.print("[SW] Yazilim Surumu  : "); Serial.println(cc320_sw);
  Serial.print("[SN] Seri Numarasi   : "); Serial.println(cc320_serial);
  Serial.println("------------------------------------------");

  for (int ch = 1; ch <= 8; ch++) {
    char statusBuf[24];
    snprintf(statusBuf, sizeof(statusBuf), "Kanal %d/8 Okunuyor", ch);
    drawStatus("Veriler Aliniyor", statusBuf);

    refreshChannel(ch);
    int idx = ch - 1;

    Serial.printf("[ST%d] Kanal %d | Mod: %d (%s) | Tetik: %s (IP=%d) | DL: %s | PL: %s\n",
                  ch, ch, channels[idx].mode, getModeName(channels[idx].mode),
                  getTriggerName(channels[idx].trigger).c_str(), channels[idx].trigger,
                  channels[idx].delay_str, channels[idx].width_str);
  }

  Serial.println("==========================================\n");

  readGeneralSettings();

  return true;
}

//  Sayisal Deger Giris Ekrani (Gecikme / Darbe Icin) 
String numericEntryScreen(const char* title, const String& initialVal) {
  String val = "";
  for (unsigned int i = 0; i < initialVal.length(); i++) {
    char c = initialVal[i];
    if (isDigit(c) || c == '.') val += c;
  }

  bool needRedraw = true;
  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader(title, 15);

      u8g2.setFont(u8g2_font_9x18B_tf);
      String dsp = val + " ms_";
      u8g2.drawStr(6, 38, dsp.c_str());

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 54, "0-9:Rakam  A:Nokta");
      u8g2.drawStr(2, 63, "*:Sil/Iptal  #:Kaydet");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k >= '0' && k <= '9') {
      if (val.length() < 8) { val += k; needRedraw = true; }
    } else if (k == 'A') {
      if (val.length() > 0 && val.indexOf('.') == -1) { val += '.'; needRedraw = true; }
    } else if (k == '*') {
      if (val.length() > 0) { val = val.substring(0, val.length() - 1); needRedraw = true; }
      else return ""; // Iptal
    } else if (k == '#') {
      if (val.length() > 0) return val;
    }
  }
}

//  Tetik Kaynagi Secim Ekrani (C Tusu) 
// 0=IP0, 1-8=IP1-IP8, 9-16=OP1-OP8
void changeTriggerScreen(int chIdx) {
  const int totalSources = 17; // 1 dahili (IP0) + 8 IP + 8 OP
  int sourceValues[17] = {0, 1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16};

  int sel = 0;
  for (int i = 0; i < totalSources; i++) {
    if (sourceValues[i] == channels[chIdx].trigger) {
      sel = i;
      break;
    }
  }

  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      String header = "TETIK (CH" + String(chIdx + 1) + ")";
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= totalSources) break;

        int y = 25 + (i * 13);
        int sVal = sourceValues[idx];
        String row = getTriggerName(sVal);
        if (sVal >= 1 && sVal <= 8) row += " (Sensor)";
        else if (sVal >= 9 && sVal <= 16) row += " (Cikis)";

        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec/Kaydet *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + totalSources) % totalSources;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % totalSources;
      needRedraw = true;
    } else if (k == '*') {
      return; // Iptal
    } else if (k == '#') {
      int newTrig = sourceValues[sel];
      drawStatus("Tetik Degistiriliyor", getTriggerName(newTrig).c_str());

      int chNum = chIdx + 1;
      String rsCmd = "RS" + String(chNum) + "," +
                     String(channels[chIdx].mode) + "," +
                     String(newTrig) + "," +
                     String(channels[chIdx].gate) + "," +
                     String(channels[chIdx].flags);

      if (sendCC320Command(rsCmd)) {
        saveToCC320EEPROM();
        refreshChannel(chNum);
        drawStatus("Basariyla", "Kaydedildi!", true);
        delay(800);
      } else {
        drawStatus("Hata Olustu!", "Degistirilemedi", true);
        delayWithLed(1200);
      }
      return;
    }
    delay(15);
  }
}

// ─── Encoder Sayac Canli Ekrani (VL komutu) ─────────────────────
// HTTP Port 80 uzerinden web komutu atip yanit alma (Web arayuzunun yaptigi sey)
String getWebCommandOutput(const char* ip, const String& cmd) {
  WiFiClient http;
  http.setTimeout(400);
  if (!http.connect(ip, 80)) return "";

  http.print("GET /general.htm?cmd=" + cmd + "&submit3=Send HTTP/1.0\r\nHost: " + String(ip) + "\r\nConnection: close\r\n\r\n");

  unsigned long start = millis();
  String buffer = "";
  while (http.connected() && millis() - start < 600) {
    while (http.available()) {
      char c = http.read();
      buffer += c;
    }
  }
  http.stop();

  // "Previous output:" sonrasindaki kismi yakala
  int pOut = buffer.indexOf("Previous output:");
  if (pOut != -1) {
    int startVal = pOut + 16;
    int endVal = buffer.indexOf("<", startVal);
    if (endVal == -1) endVal = buffer.indexOf("\n", startVal);
    String res = buffer.substring(startVal, endVal);
    res.replace("&gt;", "");
    res.replace(">", "");
    res.trim();
    return res;
  }
  return "";
}

void encoderCounterScreen() {
  String lastDisplay = "---";
  int failCount = 0;

  while (true) {
    String resp = "";

    clearPendingHeartbeat();
    while (cc320Client.available()) cc320Client.read();
    cc320Client.print("EN\r");
    resp = readCC320Response(150);

    if (resp.length() == 0 || resp.indexOf("Err") != -1) {
      resp = getWebCommandOutput(cc320_ip, "en");
    }

    resp.replace(">", "");
    resp.replace("\r", "");
    resp.replace("\n", "");
    resp.trim();

    int vlIdx = resp.indexOf("VL");
    if (vlIdx != -1) resp = resp.substring(vlIdx + 2);
    resp.trim();

    Serial.print("[Sayac Okuma]: "); Serial.println(resp);

    if (resp.length() > 0 && resp.indexOf("Err") == -1) {
      lastDisplay = resp;
      failCount = 0;
      cc320Connected = true;
    } else {
      failCount++;
      if (failCount >= 3 || WiFi.status() != WL_CONNECTED) {
        cc320Connected = false;
      }
    }

    u8g2.clearBuffer();
    drawHeader("ENCODER SAYAC");

    u8g2.setFont(u8g2_font_7x13B_tr);
    String show = lastDisplay;
    if (show.length() > 14) {
      show = show.substring(show.length() - 14);
    }
    u8g2.drawStr(4, 38, show.c_str());

    u8g2.setFont(u8g2_font_4x6_tr);
    const char* reNames[] = {"RE0:Kapali", "RE1:TekFaz", "RE2:Quad"};
    u8g2.drawStr(4, 52, reNames[encoderMode]);
    u8g2.drawStr(2, 63, "Cevirin!  *:Geri");
    u8g2.sendBuffer();

    unsigned long tWait = millis();
    while (millis() - tWait < 100) {
      heartbeat();
      char k = readKey();
      if (k == '*') return;
      delay(10);
    }
  }
}

void changeEncoderScreen() {
  const char* reLabels[] = {"RE0: Kapali", "RE1: Tek Faz (QEA)", "RE2: Quad (QEA+QEB)"};
  int sel = encoderMode;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader("ENCODER MODU");
      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int y = 25 + (i * 13);
        if (i == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, reLabels[i]);
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, reLabels[i]);
        }
      }
      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Kyd A:Sayac *:Ipt");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 3) % 3;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 3;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == 'A') {
      encoderCounterScreen();
      needRedraw = true;
    } else if (k == '#') {
      String reCmd = "RE" + String(sel);
      drawStatus("Encoder Ayarlaniyor", reCmd.c_str());
      if (sendCC320Command(reCmd)) {
        encoderMode = sel;
        saveToCC320EEPROM();
        drawStatus("Encoder Kaydedildi!", reLabels[sel], true);
        delay(1000);
      } else {
        drawStatus("Hata!", "Encoder yazilamadi", true);
        delayWithLed(1200);
      }
      return;
    }
    delay(15);
  }
}

//  Bayrak (Flags) Duzenleme Ekrani (D Tusu)
void changeFlagsScreen(int chIdx) {
  const int  bits[7]  = {1, 2, 4, 8, 16, 32, 64};
  const char* names[7] = {
    "I: Dusen Kenar",
    "O: Ters Cikis",
    "G: Ters Gate",
    "E: Eth Mesaj",
    "F: FIFO Kuyruk",
    "R: Resync Mod",
    "P: Resync Yok"
  };

  int tempFlags = channels[chIdx].flags;
  int sel = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      String header = "BAYRAK (CH" + String(chIdx + 1) + ")";
      drawHeader(header.c_str());

      drawFlags(tempFlags, 17);

      int curX = 4 + sel * 17;
      u8g2.drawBox(curX + 1, 29, 13, 2);

      u8g2.setFont(u8g2_font_6x10_tr);
      u8g2.drawStr(4, 43, names[sel]);
      String stateStr = String("Durum: ") + ((tempFlags & bits[sel]) ? "ACIK" : "KAPALI");
      u8g2.drawStr(4, 54, stateStr.c_str());

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2/8:Gez A:Deg #:Kaydet *:Iptal");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2' || k == '4') {
      sel = (sel - 1 + 7) % 7;
      needRedraw = true;
    } else if (k == '8' || k == '6') {
      sel = (sel + 1) % 7;
      needRedraw = true;
    } else if (k == 'A' || k == '5') {
      tempFlags ^= bits[sel];
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      drawStatus("Kaydediliyor...", "Bayraklar");
      int chNum = chIdx + 1;
      String rsCmd = "RS" + String(chNum) + "," +
                     String(channels[chIdx].mode) + "," +
                     String(channels[chIdx].trigger) + "," +
                     String(channels[chIdx].gate) + "," +
                     String(tempFlags);
      if (sendCC320Command(rsCmd)) {
        saveToCC320EEPROM();
        refreshChannel(chNum);
        drawStatus("Bayraklar", "Kaydedildi!");
        delay(800);
      } else {
        drawStatus("Hata!", "Bayrak yazilamadi");
        delayWithLed(1200);
      }
      return;
    }
    delay(15);
  }
}

//  3. EKRAN: Kanal Detay ve Ayar Ekrani 
void channelDetailScreen(int chIdx) {
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      String header = "CH" + String(chIdx + 1) + " " + getModeName(channels[chIdx].mode);
      drawHeader(header.c_str());

      u8g2.setFont(u8g2_font_6x10_tr);
      String dlStr = "DL: " + shortVal(channels[chIdx].delay_str);
      u8g2.drawStr(4, 25, dlStr.c_str());

      String plStr = "PL: " + shortVal(channels[chIdx].width_str);
      u8g2.drawStr(4, 35, plStr.c_str());

      String ipStr = "IP: " + getTriggerName(channels[chIdx].trigger);
      u8g2.drawStr(4, 45, ipStr.c_str());

      drawFlags(channels[chIdx].flags, 47);

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "A:DL B:PL C:IP D:Flg 0:Tst *:Gr");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '*') {
      return;
    }
    else if (k == 'A') {
      String newDL = numericEntryScreen("GECIKME (ms):", periodToMsText(channels[chIdx].delay_str));
      if (newDL.length() > 0) {
        drawStatus("Kaydediliyor...", (newDL + "ms").c_str());
        int chNum = chIdx + 1;
        String rtCmd = "RT" + String(chNum) + "," + String(channels[chIdx].width_str) + "," + newDL + "ms";
        if (sendCC320Command(rtCmd)) {
          saveToCC320EEPROM();
          refreshChannel(chNum);
          drawStatus("Gecikme Guncellendi!", (newDL + "ms").c_str());
          delay(800);
        } else {
          drawStatus("Hata!", "Gecikme yazilamadi");
          delayWithLed(1200);
        }
      }
      needRedraw = true;
    }
    else if (k == 'B') {
      String newPL = numericEntryScreen("DARBE (ms):", periodToMsText(channels[chIdx].width_str));
      if (newPL.length() > 0) {
        drawStatus("Kaydediliyor...", (newPL + "ms").c_str());
        int chNum = chIdx + 1;
        String rtCmd = "RT" + String(chNum) + "," + newPL + "ms," + String(channels[chIdx].delay_str);
        if (sendCC320Command(rtCmd)) {
          saveToCC320EEPROM();
          refreshChannel(chNum);
          drawStatus("Darbe Guncellendi!", (newPL + "ms").c_str());
          delay(800);
        } else {
          drawStatus("Hata!", "Darbe yazilamadi");
          delayWithLed(1200);
        }
      }
      needRedraw = true;
    }
    else if (k == 'C') {
      changeTriggerScreen(chIdx);
      needRedraw = true;
    }
    else if (k == 'D') {
      changeFlagsScreen(chIdx);
      needRedraw = true;
    }
    else if (k == '0') {
      int trig = channels[chIdx].trigger;
      drawStatus("TEST TETIGI!", "Gonderiliyor...");

      if (trig <= 8) {
        sendCC320Command("MP" + String(trig));
      } else {
        sendCC320Command("RV" + String(chIdx + 1) + ",1");
        delay(20);
        sendCC320Command("RV" + String(chIdx + 1) + ",0");
      }
      drawStatus("TEST TETIGI!", "Firlatildi! [OK]");
      delay(700);
      needRedraw = true;
    }
    delay(15);
  }
}

//  Genel Ayarlar Ekrani (Encoder + Dahili Tetik Periyodu)
void generalSettingsScreen() {
  const char* reShort[3] = {"Kapali", "TekFaz", "Quad"};
  int sel = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      int reIdx = (encoderMode >= 0 && encoderMode <= 2) ? encoderMode : 0;
      String rows[3];
      rows[0] = String("Encoder: ") + reShort[reIdx];
      rows[1] = String("Tetik Per: ") + shortVal(triggerPeriodStr);
      rows[2] = "Encoder Sayac";

      u8g2.clearBuffer();
      drawHeader("GENEL AYARLAR");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int y = 25 + (i * 13);
        if (i == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, rows[i].c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, rows[i].c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Sec *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + 3) % 3;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % 3;
      needRedraw = true;
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      if (sel == 0) {
        changeEncoderScreen();
      } else if (sel == 1) {
        String newP = numericEntryScreen("TETIK PERIYOT", periodToMsText(triggerPeriodStr));
        if (newP.length() > 0) {
          String cmd = "RB1,0";
          if (newP.toFloat() != 0) cmd = "RB1," + newP + "ms";
          drawStatus("Kaydediliyor...", cmd.c_str());
          if (sendCC320Command(cmd)) {
            saveToCC320EEPROM();
            readGeneralSettings();
            drawStatus("Periyot Guncellendi", triggerPeriodStr);
            delay(900);
          } else {
            drawStatus("Hata!", "Periyot yazilamadi");
            delayWithLed(1200);
          }
        }
      } else {
        encoderCounterScreen();
      }
      needRedraw = true;
    }
    delay(15);
  }
}

//  2. EKRAN: Kanal Listesi (Genel Ayarlar + CH1 - CH8) 
void channelListScreen() {
  const int total = 9;   // 0 = GENEL AYARLAR, 1-8 = CH1-CH8
  int sel = 0;
  int top = 0;
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      if (sel < top) top = sel;
      if (sel >= top + 3) top = sel - 2;

      u8g2.clearBuffer();
      drawHeader("KANALLAR 1-8");

      u8g2.setFont(u8g2_font_6x10_tr);
      for (int i = 0; i < 3; i++) {
        int idx = top + i;
        if (idx >= total) break;

        int y = 25 + (i * 13);
        String row;
        if (idx == 0) {
          row = "GENEL AYARLAR";
        } else {
          int c = idx - 1;
          row = "CH" + String(c + 1) + ": " + shortVal(channels[c].delay_str) + "/" + shortVal(channels[c].width_str);
        }

        if (idx == sel) {
          u8g2.drawBox(0, y - 10, 128, 12);
          u8g2.setDrawColor(0);
          u8g2.drawStr(4, y, row.c_str());
          u8g2.setDrawColor(1);
        } else {
          u8g2.drawStr(4, y, row.c_str());
        }
      }

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "2:^ 8:v #:Detay/Ayar *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '2') {
      sel = (sel - 1 + total) % total;
      needRedraw = true;
    } else if (k == '8') {
      sel = (sel + 1) % total;
      needRedraw = true;
    } else if (k == '#') {
      if (sel == 0) generalSettingsScreen();
      else channelDetailScreen(sel - 1);
      needRedraw = true;
    } else if (k == '*') {
      return;
    }
    delay(15);
  }
}

//  1. EKRAN: Cihaz Bilgi Ekrani 
void deviceInfoScreen() {
  fetchCC320Data();
  bool needRedraw = true;

  while (true) {
    if (needRedraw) {
      u8g2.clearBuffer();
      drawHeader("CC320 BILGI", 12);

      u8g2.setFont(u8g2_font_6x10_tr);
      String snLine = "Seri No: " + String(cc320_serial);
      u8g2.drawStr(2, 23, snLine.c_str());

      String hwLine = "Donanim: " + String(cc320_hw);
      u8g2.drawStr(2, 33, hwLine.c_str());

      String swLine = "Yazilim: " + String(cc320_sw);
      u8g2.drawStr(2, 43, swLine.c_str());

      String ipLine = "IP: " + String(cc320_ip);
      u8g2.drawStr(2, 53, ipLine.c_str());

      u8g2.setFont(u8g2_font_4x6_tr);
      u8g2.drawStr(2, 63, "#:Kanallar  *:Geri");
      u8g2.sendBuffer();
      needRedraw = false;
    } else {
      updateStatusCorner();
    }

    char k = readKey();
    if (k == '#') {
      channelListScreen();
      needRedraw = true;
    } else if (k == '*') {
      return;
    }
    delay(15);
  }
}

//  CC320 Baglan 
bool tryConnectCC320(const char* ip) {
  strlcpy(cc320_ip, ip, sizeof(cc320_ip));
  drawStatus("CC320 Baglaniyor", cc320_ip);
  Serial.print("CC320 deneniyor: "); Serial.println(cc320_ip);

  if (cc320Client.connect(cc320_ip, CC320_PORT)) {
    cc320Connected   = true;
    waitingHeartbeat = false;
    lastHeartbeat    = millis();
    addToHistory(cc320_ip);
    saveConfig();
    return true;
  }
  cc320Connected = false;
  return false;
}

//  IP Giris Ekrani 
void drawIPEntry(const String& ip) {
  u8g2.clearBuffer();
  drawHeader("IP GIRINIZ:", 15);

  u8g2.setFont(u8g2_font_7x13B_tr);
  String display = ip + "_";
  u8g2.drawStr(4, 38, display.c_str());

  u8g2.setFont(u8g2_font_4x6_tr);
  u8g2.drawStr(2, 54, "A:Nokta  *:Sil  #:Tamam");
  u8g2.sendBuffer();
}

String ipEntryScreen() {
  String ip = "";
  drawIPEntry(ip);

  while (true) {
    updateStatusCorner();
    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k >= '0' && k <= '9') {
      if (ip.length() < 15) {
        ip += k;
        drawIPEntry(ip);
      }
    } else if (k == 'A') {
      if (ip.length() > 0 && ip.charAt(ip.length() - 1) != '.' && ip.length() < 15) {
        ip += '.';
        drawIPEntry(ip);
      }
    } else if (k == '*') {
      if (ip.length() > 0) {
        ip = ip.substring(0, ip.length() - 1);
        drawIPEntry(ip);
      } else {
        return "";
      }
    } else if (k == '#') {
      if (ip.length() >= 7) return ip;
    }
  }
}

//  IP Secim Ekrani (Liste) 
void drawIPSelectMenu(const char* list[], int count, int sel) {
  u8g2.clearBuffer();
  drawHeader("IP SECIMI");

  u8g2.setFont(u8g2_font_6x10_tr);
  for (int i = 0; i < count; i++) {
    int y = 24 + i * 13;
    if (i == sel) {
      u8g2.drawBox(0, y - 10, 128, 12);
      u8g2.setDrawColor(0);
      u8g2.drawStr(4, y, list[i]);
      u8g2.setDrawColor(1);
    } else {
      u8g2.drawStr(4, y, list[i]);
    }
  }
  u8g2.sendBuffer();
}

void startIPSelectScreen() {
  const char* ipList[4];
  int ipCount = 0;
  for (int i = 0; i < 3; i++) {
    if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
  }
  ipList[ipCount++] = "Yeni IP Gir";

  int sel = 0;
  drawIPSelectMenu(ipList, ipCount, sel);

  while (true) {
    updateStatusCorner();
    char k = readKey();
    if (k == 0) { delay(15); continue; }

    if (k == '2') {
      sel = (sel - 1 + ipCount) % ipCount;
      drawIPSelectMenu(ipList, ipCount, sel);
    } else if (k == '8') {
      sel = (sel + 1) % ipCount;
      drawIPSelectMenu(ipList, ipCount, sel);
    } else if (k == '*') {
      return;
    } else if (k == '#') {
      String chosenIP;
      if (sel == ipCount - 1) {
        chosenIP = ipEntryScreen();
        if (chosenIP.length() == 0) {
          ipCount = 0;
          for (int i = 0; i < 3; i++) {
            if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
          }
          ipList[ipCount++] = "Yeni IP Gir";
          sel = 0;
          drawIPSelectMenu(ipList, ipCount, sel);
          continue;
        }
      } else {
        chosenIP = String(ipList[sel]);
      }

      if (tryConnectCC320(chosenIP.c_str())) {
        deviceInfoScreen();
        return;
      } else {
        drawStatus("GARDASOFT", "Bulunamadi!", true);
        waitForBack();
        ipCount = 0;
        for (int i = 0; i < 3; i++) {
          if (strlen(ip_history[i]) > 0) ipList[ipCount++] = ip_history[i];
        }
        ipList[ipCount++] = "Yeni IP Gir";
        sel = 0;
        drawIPSelectMenu(ipList, ipCount, sel);
      }
    }
  }
}

//  Ana Menu 
const char* menuItems[] = {
  "CC320 Baglan",
  "WiFi Sifirla"
};
const int menuCount = 2;
int selectedItem = 0;

void drawMenu() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_7x13B_tr);
  u8g2.drawStr(18, 11, "GARDASOFT");
  u8g2.drawHLine(0, 13, 128);
  u8g2.setFont(u8g2_font_6x10_tr);
  for (int i = 0; i < menuCount; i++) {
    int y = 30 + (i * 16);
    if (i == selectedItem) {
      u8g2.drawStr(2, y, ">");
      u8g2.drawBox(10, y - 10, 117, 12);
      u8g2.setDrawColor(0);
      u8g2.drawStr(12, y, menuItems[i]);
      u8g2.setDrawColor(1);
    } else {
      u8g2.drawStr(12, y, menuItems[i]);
    }
  }
  u8g2.setFont(u8g2_font_4x6_tr);
  u8g2.drawStr(2, 63, "2:Yukari  8:Asagi  #:Sec");
  u8g2.sendBuffer();
}

//  Menu Aksiyonlari 
void menuAction(int item) {
  switch (item) {

    //  0: CC320 Baglan 
    case 0: {
      startIPSelectScreen();
      break;
    }

    //  1: WiFi Sifirla 
    case 1: {
      drawStatus("WiFi Siliniyor", "...");
      delay(600);
      cc320Client.stop();
      cc320Connected = false;

      WiFiManager wm;
      wm.resetSettings();
      WiFi.disconnect(false);
      delay(300);

      drawStatus("WiFi Unutuldu!", "Yeniden basliyor...");
      delay(1500);
      ESP.restart();
      break;
    }
  }
}

//  Wi-Fi Hata / Kopma Nedeni Aciklayicilari (Serial Tani)
const char* wifiReasonText(uint8_t reason) {
  switch (reason) {
    case 1:   return "Belirsiz hata (UNSPECIFIED)";
    case 2:   return "Kimlik dogrulama suresi doldu (Sifre/WPA uyumsuz?)";
    case 3:   return "AP baglantiyi sonlandirdi (AUTH_LEAVE)";
    case 4:   return "Zaman asimi / hareketsizlik (ASSOC_EXPIRE)";
    case 5:   return "AP kapasitesi dolu (ASSOC_TOOMANY)";
    case 6:
    case 7:   return "Yetkisiz paket (NOT_AUTHED/ASSOCED)";
    case 8:   return "Istasyon ayrildi (ASSOC_LEAVE)";
    case 13: case 14: case 16: case 17: case 18:
    case 19: case 20: case 21: case 22:
              return "Sifreleme/WPA uyumsuzlugu (WPA2-PSK/AES secin)";
    case 15:  return "Sifre yanlis veya 4-Way Handshake zaman asimi";
    case 23:  return "802.1X kimlik dogrulama hatasi";
    case 24:  return "Sifreleme algoritmasi reddedildi";
    case 200: return "Sinyal cok zayif / mesafe uzak (BEACON_TIMEOUT)";
    case 201: return "Ag bulunamadi - 5GHz / menzil disi (NO_AP_FOUND)";
    case 202: return "Sifre yanlis veya WPA3 reddi (AUTH_FAIL)";
    case 203: return "Baglanti reddedildi - MAC filtresi/kanal/mesafe (ASSOC_FAIL)";
    case 204: return "Sifre yanlis / el sikisma zaman asimi (HANDSHAKE_TIMEOUT)";
    default:  return "Bilinmeyen neden";
  }
}

const char* wifiStatusText(wl_status_t st) {
  switch (st) {
    case WL_IDLE_STATUS:     return "WL_IDLE_STATUS (Beklemede)";
    case WL_NO_SSID_AVAIL:   return "WL_NO_SSID_AVAIL (Ag bulunamadi)";
    case WL_SCAN_COMPLETED:  return "WL_SCAN_COMPLETED";
    case WL_CONNECTED:       return "WL_CONNECTED (Bagli)";
    case WL_CONNECT_FAILED:  return "WL_CONNECT_FAILED (Baglanti basarisiz)";
    case WL_CONNECTION_LOST: return "WL_CONNECTION_LOST (Baglanti koptu)";
    case WL_WRONG_PASSWORD:  return "WL_WRONG_PASSWORD (Sifre yanlis)";
    case WL_DISCONNECTED:    return "WL_DISCONNECTED (Kopuk)";
    default:                 return "Bilinmeyen durum";
  }
}

void initWiFiDiagnostics() {
  wifiConnectedHandler = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected& evt) {
    Serial.printf("[WiFi L2] AP'ye baglandi -> SSID: '%s' | Kanal: %d | Sinyal: %d dBm (DHCP IP bekleniyor...)\n",
                  evt.ssid.c_str(), evt.channel, WiFi.RSSI());
  });
  wifiGotIpHandler = WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP& evt) {
    lastWifiDisconnectReason = 0;
    Serial.printf("[WiFi IP] DHCP IP alindi -> IP: %s | GW: %s\n",
                  evt.ip.toString().c_str(), evt.gw.toString().c_str());
  });
  wifiDisconnectHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& evt) {
    lastWifiDisconnectReason = evt.reason;
    Serial.printf("[WiFi KOPMA] SSID: '%s' | Neden Kodu: %d -> %s\n",
                  evt.ssid.c_str(), evt.reason, wifiReasonText(evt.reason));
  });
}

//  Wi-Fi Baslangic Baglantisi (*: Tekrar Baglan, #: AP Portal Ac)
bool openWiFiPortal() {
  WiFi.persistent(false);
  WiFi.disconnect();
  WiFi.persistent(true);
  delay(100);

  WiFiManager wm;
  wm.setDebugOutput(true);
  wm.setConnectTimeout(20);
  wm.setConnectRetries(1);
  wm.setAPCallback([](WiFiManager* mgr) {
    apPortalActive = true;
    updateStatusLed();
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_7x13B_tr);
    u8g2.drawStr(8, 14, "GARDASOFT_AP");
    u8g2.drawHLine(0, 16, 128);
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(10, 30, "IP: 192.168.4.1");
    u8g2.drawStr(10, 42, "Ag secin, baglanin");
    u8g2.sendBuffer();
    Serial.println("[WiFiManager] Portal acildi: GARDASOFT_AP");
  });
  wm.setSaveConfigCallback([]() {
    apPortalActive = false;
    updateStatusLed();
    Serial.println("[WiFiManager] Yeni ag kaydedildi.");
    drawStatus("Kaydedildi!", "Baglaniyor...");
  });

  apPortalActive = true;
  updateStatusLed();
  bool ok = wm.startConfigPortal("GARDASOFT_AP");
  apPortalActive = false;
  updateStatusLed();
  return ok;
}

bool connectWiFiStartup() {
  WiFi.persistent(true);
  WiFi.mode(WIFI_STA);
  delay(50);

  // Kayitli ag yoksa direkt AP portalini ac
  if (WiFi.SSID().length() == 0) {
    Serial.println("[WiFi] Kayitli ag yok, AP portali aciliyor...");
    return openWiFiPortal();
  }

  while (true) {
    String savedSsid = WiFi.SSID();
    Serial.print("[WiFi] Kayitli aga baglaniliyor: ");
    Serial.println(savedSsid);

    WiFi.begin();

    unsigned long startMs = millis();
    const unsigned long timeoutMs = 15000; // Tek deneme, 15 sn
    int lastSec = -1;

    while (millis() - startMs < timeoutMs) {
      updateStatusLed();

      if (WiFi.status() == WL_CONNECTED) {
        return true;
      }

      // Kullanici beklemek istemezse # ile direkt AP portali ac
      char k = readKey();
      if (k == '#') {
        Serial.println("[WiFi] Kullanici # basti -> AP portali aciliyor");
        return openWiFiPortal();
      }

      int secLeft = (int)((timeoutMs - (millis() - startMs) + 999) / 1000);
      if (secLeft != lastSec) {
        lastSec = secLeft;
        u8g2.clearBuffer();
        u8g2.setFont(u8g2_font_7x13B_tr);
        u8g2.drawStr(2, 11, "WiFi Baglaniyor");
        u8g2.drawHLine(0, 13, 128);

        u8g2.setFont(u8g2_font_6x10_tr);
        String ssidLine = savedSsid;
        if (ssidLine.length() > 19) ssidLine = ssidLine.substring(0, 19);
        u8g2.drawStr(4, 28, ssidLine.c_str());

        char tBuf[24];
        snprintf(tBuf, sizeof(tBuf), "Bekleniyor... %dsn", secLeft);
        u8g2.drawStr(4, 42, tBuf);

        u8g2.setFont(u8g2_font_4x6_tr);
        u8g2.drawStr(2, 62, "#:Bekleme / AP Portal Ac");
        u8g2.sendBuffer();
      }

      delay(15);
    }

    // Sure doldu, baglanamadi (kayitli agi silmeden baglantiyi durdur)
    wl_status_t failStatus = WiFi.status();
    Serial.printf("[WiFi HATA] Kayitli aga baglanilamadi | Durum: %s | Son Kopma Kodu: %d (%s)\n",
                  wifiStatusText(failStatus), lastWifiDisconnectReason, wifiReasonText(lastWifiDisconnectReason));
    WiFi.persistent(false);
    WiFi.disconnect();
    WiFi.persistent(true);

    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_7x13B_tr);
    u8g2.drawStr(2, 11, "WiFi Baglanamadi");
    u8g2.drawHLine(0, 13, 128);

    u8g2.setFont(u8g2_font_6x10_tr);
    String ssidLine = savedSsid;
    if (ssidLine.length() > 19) ssidLine = ssidLine.substring(0, 19);
    u8g2.drawStr(4, 28, ssidLine.c_str());
    u8g2.drawStr(4, 42, "*: Tekrar Baglan");
    u8g2.drawStr(4, 54, "#: AP Portal Ac");
    u8g2.sendBuffer();

    while (true) {
      updateStatusLed();
      char k = readKey();
      if (k == '*') {
        Serial.println("[WiFi] Kullanici * basti -> Kayitli aga tekrar baglaniliyor");
        break;
      } else if (k == '#') {
        Serial.println("[WiFi] Kullanici # basti -> AP portali aciliyor");
        return openWiFiPortal();
      }
      delay(15);
    }
  }
}

//  Setup 
void setup() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);
  setLed(false); // Baslangicta sonuk
  initWiFiDiagnostics();

  Wire.begin(4, 5); // SDA=D2(GPIO4), SCL=D1(GPIO5)
  u8g2.begin();

  LittleFS.begin();
  loadConfig();

  //  Hosgeldiniz Ekrani 
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_10x20_tr);
  u8g2.drawStr(10, 28, "GARDASOFT");
  u8g2.setFont(u8g2_font_6x10_tr);
  u8g2.drawStr(22, 48, "Hos Geldiniz!");
  u8g2.sendBuffer();
  delay(1200);

  bool wmOK = connectWiFiStartup();

  if (wmOK) {
    Serial.print("[WiFi] Baglandi! IP: "); Serial.println(WiFi.localIP());
    drawStatus("WiFi Baglandi!", WiFi.localIP().toString().c_str());
    delayWithLed(800);
    // Direkt CC320 ekranina gec
    startIPSelectScreen();
  } else {
    Serial.println("[WiFi] HATA: Baglanti kurulamadi!");
    drawStatus("WiFi Hatasi!", "Menuye donuluyor", true);
    delayWithLed(1500);
  }

  drawMenu();
}

//  Loop 
void loop() {
  heartbeat();

  char key = readKey();
  if (key == '2') {
    selectedItem = (selectedItem - 1 + menuCount) % menuCount;
    drawMenu();
  } else if (key == '8') {
    selectedItem = (selectedItem + 1) % menuCount;
    drawMenu();
  } else if (key == '#') {
    menuAction(selectedItem);
    drawMenu();
  }
}

