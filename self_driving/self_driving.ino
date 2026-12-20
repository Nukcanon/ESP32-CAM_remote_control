#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include <WiFi.h>

// AI-Thinker
#define CAMERA_MODEL_AI_THINKER
#include "camera.h"
#include "cnn.h"

// 데이터 전송 (모터 제어 ESP32와 연결)
#define COMM_TX_PIN 13
#define COMM_RX_PIN 14

// 렌즈를 가렸는지 판단하는 기준 (0~255). 시리얼 모니터의 밝기와 무늬 값을 보고 바꿈
#define COVER_BRIGHT 70
#define COVER_PATTERN 40
#define START_COVER_MS 1000 // 출발하려면 이 시간(ms)보다 오래 가려야 함 (손이 스쳐도 출발하지 않게)

#define LED_PIN 33 // 보드 뒷면의 빨간 LED (LOW일 때 켜짐)

ESP32Camera camera;
SmallCNN cnn;

const char commands[] = {'F', 'R', 'L', 'S'}; // 학습할 때의 순서와 같음
const char *names[] = {"직진", "오른쪽", "왼쪽", "정지"};

bool ready = false;   // 카메라와 모델이 준비됨
bool driving = false; // 주행 중
int coverCount = 0;   // 렌즈를 가린 채 지나간 사진 수
unsigned long coverStart = 0; // 렌즈를 가리기 시작한 시각
bool startReady = false; // 오래 가려서 손을 떼면 출발함
bool stopHeld = false;   // 멈춘 뒤에는 손을 떼도 출발하지 않음
unsigned long startTime = 0; // 출발할 시각

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);
  Serial1.begin(9600, SERIAL_8N1, COMM_RX_PIN, COMM_TX_PIN);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  WiFi.mode(WIFI_OFF); // 와이파이를 쓰지 않음

  Serial.println("\n\n=============== ESP32 단독 주행 ===============");
  bool cameraOk = camera.begin(FRAMESIZE_QQVGA, PIXFORMAT_GRAYSCALE); // 이어진 내부 메모리 30KB가 필요해 먼저 켬
  bool modelOk = cnn.begin();
  ready = modelOk && cameraOk;
  if (!modelOk) Serial.println("모델이 없습니다. 스튜디오에서 모델과 함께 업로드하세요.");
  if (!cameraOk) Serial.println("카메라를 켤 수 없습니다. 카메라 연결을 확인하세요.");
  if (ready) {
    Serial.println("손으로 렌즈를 1초 넘게 가렸다 떼면 1초 뒤 출발, 달릴 때 가리면 정지합니다.");
    Serial.println("시리얼 모니터 명령: go (출발), stop (정지)");
  }
}

// 카메라 사진(160x120)을 뒤집고 가린 뒤 80x60으로 줄여 모델에 넣음
void prepare(const uint8_t *photo) {
  ModelHeader &s = cnn.head;
  int top = s.top / 4, bottom = 120 - s.bottom / 4, left = s.left / 4, right = 160 - s.right / 4;
  for (int y = 0; y < IMG_H; y++) {
    float *to = cnn.input.at(y, 0);
    for (int x = 0; x < IMG_W; x++) {
      int sum = 0;
      for (int py = y * 2; py < y * 2 + 2; py++) {
        for (int px = x * 2; px < x * 2 + 2; px++) {
          if (py < top || py >= bottom || px < left || px >= right) continue;
          sum += photo[(s.flipV ? 119 - py : py) * 160 + (s.flipH ? 159 - px : px)];
        }
      }
      to[x] = sum / (4 * 127.5f) - 1; // 0~255를 -1~1로 바꿈
    }
  }
}

// 렌즈를 가리면 완전히 검지는 않아도 어둡고 무늬가 사라짐
// 사진을 48칸(20x20)으로 나눠 칸마다 평균을 내면 잡음은 없어지고 무늬만 남음
int bright = 0, pattern = 0; // 전체 밝기, 가장 밝은 칸과 어두운 칸의 차이
bool isCovered(const uint8_t *photo) {
  int low = 255, high = 0, total = 0;
  for (int by = 0; by < 6; by++) {
    for (int bx = 0; bx < 8; bx++) {
      int sum = 0;
      for (int y = 0; y < 20; y += 2)
        for (int x = 0; x < 20; x += 2) sum += photo[(by * 20 + y) * 160 + bx * 20 + x];
      sum /= 100;
      low = min(low, sum);
      high = max(high, sum);
      total += sum;
    }
  }
  bright = total / 48;
  pattern = high - low;
  return bright < COVER_BRIGHT && pattern < COVER_PATTERN;
}

void checkCover(const uint8_t *photo) {
  if (isCovered(photo)) {
    if (coverCount++ == 0) coverStart = millis();
    if (coverCount >= 5 && (driving || startTime)) { // 달리는 중에는 바로 멈춤
      driving = false;
      startTime = 0;
      stopHeld = true;
      Serial.println("정지");
    }
    if (!stopHeld && !startReady && millis() - coverStart > START_COVER_MS) {
      startReady = true;
      Serial.println("손을 떼면 출발합니다.");
    }
  } else {
    if (startReady) startTime = millis() + 1000;
    coverCount = 0;
    startReady = false;
    stopHeld = false;
  }
  if (startTime && millis() > startTime) {
    startTime = 0;
    driving = true;
    Serial.println("출발");
  }
}

void readSerial() {
  if (!Serial.available()) return;
  String input = Serial.readStringUntil('\n');
  input.trim();
  if (input == "go") driving = ready;
  else if (input == "stop") driving = false;
  else if (input == "test") testPhoto();
  else if (input == "photo") sendPhoto();
}

// PC에서 보낸 사진(80x60)을 판단해 PC의 결과와 비교
void testPhoto() {
  uint8_t line[IMG_W];
  Serial.println("ready");
  for (int y = 0; y < IMG_H; y++) {
    if (Serial.readBytes(line, IMG_W) != IMG_W) return;
    for (int x = 0; x < IMG_W; x++) cnn.input.at(y, 0)[x] = line[x] / 127.5f - 1;
  }
  unsigned long start = micros();
  int best = cnn.predict();
  Serial.printf("result %d %.5f %.5f %.5f %.5f %lu\n", best, cnn.result[0], cnn.result[1], cnn.result[2], cnn.result[3], micros() - start);
}

// 모델이 보는 사진을 PC로 보냄
void sendPhoto() {
  Serial.println("photo");
  for (int y = 0; y < IMG_H; y++)
    for (int x = 0; x < IMG_W; x++) Serial.write((uint8_t)((cnn.input.at(y, 0)[x] + 1) * 127.5f + 0.5f));
  Serial.println();
}

void loop() {
  static unsigned long lastPrint = 0, lastPhoto = 0;
  readSerial();
  if (!ready) {
    digitalWrite(LED_PIN, millis() / 100 % 2); // 빠르게 깜빡임: 준비 안 됨
    delay(10);
    return;
  }

  camera_fb_t *photo = camera.capture();
  if (!photo) return;
  checkCover(photo->buf);
  prepare(photo->buf);
  esp_camera_fb_return(photo);

  unsigned long start = millis();
  int best = cnn.predict();
  unsigned long spent = millis() - start;

  Serial1.println(driving ? commands[best] : 'S');

  // 주행 중에는 계속 켜짐, 손을 떼면 출발할 때와 출발 직전에는 깜빡임
  digitalWrite(LED_PIN, startReady || startTime ? millis() / 100 % 2 : !driving);

  if (millis() - lastPrint > 500) {
    lastPrint = millis();
    Serial.printf("%s | %s %.0f%% | 판단 %lu ms | 1초에 %.1f번 | 밝기 %d 무늬 %d\n", driving ? "주행" : "대기", names[best],
                  cnn.result[best] * 100, spent, 1000.0 / (millis() - lastPhoto), bright, pattern);
  }
  lastPhoto = millis();
}
