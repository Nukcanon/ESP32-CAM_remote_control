#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "WiFi.h"
#include <WiFiUdp.h>
#include <Preferences.h>

// AI-Thinker
#define CAMERA_MODEL_AI_THINKER
#include "camera.h"

WiFiServer camServer(80);
WiFiServer motServer(81);
WiFiUDP videoUdp; // 영상은 UDP 80번으로 보냄
ESP32Camera camera;
Preferences preferences;

// 데이터 전송
#define COMM_TX_PIN 13
#define COMM_RX_PIN 14

// 한 번에 보내는 사진 조각의 크기
#define PART_SIZE 1400

String ssid = "";
String password = "";
int wifiMode = 1;

void motorTask(void * parameter);
void wifiTask(void * parameter);

// MAC 주소 기반 SSID 생성
String getMacSSID() {
  uint8_t mac[6];
  esp_efuse_mac_get_default(mac);
  char macStr[20];
  sprintf(macStr, "ESP32-CAM-%02X%02X", mac[4], mac[5]); // 뒤 4자리 활용
  return String(macStr);
}

// WiFi 설정 메뉴
void configWiFi() {
  Serial.println("\n\n========================================");
  Serial.println("      WiFi Configuration Mode           ");
  Serial.println("========================================");
  Serial.println("Select Mode:");
  Serial.println(" 1 : Connect to Router (Station Mode)");
  Serial.println(" 2 : Create Hotspot (AP Mode)");
  Serial.print("Input Mode (1 or 2) > ");

  while (Serial.available() == 0) delay(10);
  int mode = Serial.parseInt();
  while(Serial.available()) Serial.read();
  
  if(mode != 1 && mode != 2) mode = 1;
  Serial.println(mode);

  if(mode == 1) {
    // [모드 1] Station 모드
    Serial.println("\n[Mode 1] Connect to Router");
    Serial.println("Input Router SSID > ");
    while (Serial.available() == 0) delay(10);
    ssid = Serial.readStringUntil('\n'); ssid.trim();
    Serial.println(ssid);
  } else {
    // [모드 2] AP 모드
    Serial.println("\n[Mode 2] Create Access Point");
    ssid = getMacSSID();
    Serial.print("SSID: ");
    Serial.println(ssid);
  }

  Serial.println("Input Password (min 8 chars) > ");
  Serial.flush();

  while (Serial.available() == 0) delay(100);
  password = Serial.readStringUntil('\n'); password.trim();
  Serial.println(password);

  preferences.begin("wifi-config", false);
  preferences.putInt("mode", mode);
  preferences.putString("ssid", ssid);
  preferences.putString("password", password);
  preferences.end();

  Serial.println("\n[Success] Saved! Restarting system...");
  delay(1000);
  ESP.restart();
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);
  
  Serial1.begin(9600, SERIAL_8N1, COMM_RX_PIN, COMM_TX_PIN);
  
  delay(2000);

  // 카메라 초기화
  Serial.print("Initializing Camera... ");
  // QQVGA, QVGA, VGA 등 해상도 선택
  if (camera.begin(FRAMESIZE_QVGA, PIXFORMAT_JPEG)) {
    Serial.println("OK!");
  } else {
    Serial.println("FAILED!");
    Serial.println("Check camera module connection.");
  }

  preferences.begin("wifi-config", true);
  wifiMode = preferences.getInt("mode", 0);
  ssid = preferences.getString("ssid", "");
  password = preferences.getString("password", "");
  preferences.end();

  if (wifiMode == 0 || ssid == "") {
    configWiFi();
  }

  if (wifiMode == 2) {
    // AP 모드
    Serial.println("\n[Starting AP Mode]");
    WiFi.softAP(ssid.c_str(), password.c_str());
    
    Serial.print("AP Created! Connect to SSID: "); Serial.println(ssid);
    Serial.print("Server IP: "); Serial.println(WiFi.softAPIP());
  } else {
    // Station 모드
    Serial.println("\n[Connecting to Router]");
    Serial.print("SSID: "); Serial.println(ssid);
    WiFi.begin(ssid.c_str(), password.c_str());
    WiFi.setSleep(false); // 절전을 꺼서 지연 줄이기
    
    int retry = 0;
    while (WiFi.status() != WL_CONNECTED) {
      delay(500); Serial.print(".");
      if (++retry > 30) { 
        // 연결될 때까지 다시 시도
        Serial.println("\nConnection Timeout! Retrying... (type 'setup' to change WiFi)");
        retry = 0;
        WiFi.disconnect();
        delay(100);
        WiFi.begin(ssid.c_str(), password.c_str());
      }
      if (Serial.available()) {
        String input = Serial.readStringUntil('\n'); input.trim();
        if (input.equalsIgnoreCase("setup")) configWiFi();
      }
    }
    Serial.println("\nConnected!");
    Serial.print("Server IP: "); Serial.println(WiFi.localIP());
  }

  // 4. 서버 시작
  camServer.begin();
  motServer.begin();
  videoUdp.begin(80);

  Serial.println("\n--------------------------------------------------");
  Serial.println("System Ready. To re-configure, type 'setup'.");
  Serial.printf("Video Stream : %s:80\n", (wifiMode==2 ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str());
  Serial.printf("Motor Control: %s:81\n", (wifiMode==2 ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str());
  Serial.println("--------------------------------------------------");

  xTaskCreate(motorTask, "motor Task", 10000, NULL, 1, NULL);
  if (wifiMode != 2) xTaskCreate(wifiTask, "wifi Task", 4096, NULL, 1, NULL);
}

IPAddress viewerIP;
uint16_t viewerPort = 0;
unsigned long lastRequest = 0;
WiFiClient camClient;

// 사진 한 장을 나눠서 보냄: 사진 번호(2바이트), 조각 번호, 조각 수, 내용
void sendVideo() {
  static uint8_t packet[4 + PART_SIZE];
  static uint16_t number = 0;

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) { delay(10); return; }

  int count = (fb->len + PART_SIZE - 1) / PART_SIZE;
  number++;
  for (int i = 0; i < count; i++) {
    size_t size = min((size_t)PART_SIZE, fb->len - i * PART_SIZE);
    packet[0] = number & 255;
    packet[1] = number >> 8;
    packet[2] = i;
    packet[3] = count;
    memcpy(packet + 4, fb->buf + i * PART_SIZE, size);

    for (int retry = 0; retry < 10; retry++) { // 보낼 자리가 없으면 잠깐 기다림
      videoUdp.beginPacket(viewerIP, viewerPort);
      videoUdp.write(packet, 4 + size);
      if (videoUdp.endPacket()) break;
      delay(2);
    }
  }
  esp_camera_fb_return(fb);
}

void loop() {
  // 시리얼 모니터에서 'setup' 입력 시 설정 진입
  if (Serial.available()) {
    String input = Serial.readStringUntil('\n');
    input.trim();
    if (input.equalsIgnoreCase("setup")) {
      camServer.stop();
      motServer.stop();
      videoUdp.stop();
      configWiFi();
    }
  }

  // PC가 요청하는 동안 최신 사진만 계속 보냄
  while (videoUdp.parsePacket() > 0) {
    if (videoUdp.read() == 'N') { // 자동차를 찾는 신호에는 대답만 함
      videoUdp.flush();
      videoUdp.beginPacket(videoUdp.remoteIP(), videoUdp.remotePort());
      videoUdp.print("CAM");
      videoUdp.endPacket();
      continue;
    }
    viewerIP = videoUdp.remoteIP();
    viewerPort = videoUdp.remotePort();
    videoUdp.flush();
    lastRequest = millis();
  }
  if (viewerPort && millis() - lastRequest < 1000) {
    sendVideo();
    return;
  }

  // 예전 프로그램은 TCP로 한 장씩 요청함
  if (camServer.hasClient()) { // 새로 연결한 쪽으로 바꿈
    camClient = camServer.available();
    camClient.setNoDelay(true);
  }
  if (camClient.available()) {
    if (camClient.read() == 12) {
      camera_fb_t *fb = esp_camera_fb_get();
      if (!fb) return;
      camClient.write((const uint8_t *)&fb->len, 4);
      camClient.write(fb->buf, fb->len);
      esp_camera_fb_return(fb);
    }
  } else {
    delay(1);
  }
}

// 쉬는 동안에도 연결을 유지하고, 끊기면 다시 연결함
void wifiTask(void * parameter) {
  WiFiUDP alive;
  bool lost = false;
  for(;;) {
    if (WiFi.status() == WL_CONNECTED) {
      if (lost) { Serial.print("\nReconnected! Server IP: "); Serial.println(WiFi.localIP()); }
      lost = false;
      alive.beginPacket(WiFi.gatewayIP(), 9); // 5초마다 작은 신호를 보냄
      alive.write('.');
      alive.endPacket();
      delay(5000);
    } else {
      if (!lost) Serial.println("\nWiFi Lost! Reconnecting...");
      lost = true;
      WiFi.disconnect();
      delay(100);
      WiFi.begin(ssid.c_str(), password.c_str());
      for (int i = 0; i < 20 && WiFi.status() != WL_CONNECTED; i++) delay(500);
    }
  }
}

// 모터 제어
void motorTask(void * parameter) {
  for(;;) {
    WiFiClient client = motServer.available();
    if (client) {
      client.setNoDelay(true);
      while (client.connected() && !motServer.hasClient()) { // 새로 연결한 쪽으로 바꿈
        if(client.available()) {
          String cmdStr = client.readStringUntil('\n');
          cmdStr.trim(); // 공백 제거

          if (cmdStr.length() > 0) {
            Serial1.println(cmdStr);
            // Serial.println("To Car: " + cmdStr); 
          }
        } else {
          delay(1);
        }
      }
    }
    delay(10);
  }
}