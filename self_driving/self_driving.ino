#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include <WiFi.h>
#include <Preferences.h>

// AI-Thinker
#define CAMERA_MODEL_AI_THINKER
#include "camera.h"
#include "cnn.h"

// 데이터 전송 (모터 제어 ESP32와 연결)
#define COMM_TX_PIN 13
#define COMM_RX_PIN 14

// 설정 (보드에 저장, 시리얼 모니터나 스튜디오에서 바꿈)
struct Setting {
  const char *name; // 시리얼 명령 이름
  int value, standard, low, high;
  const char *help;
};
Setting settings[] = {
  {"bright", 120, 120, 0, 255, "cover: brightness below this"},          // 렌즈를 가렸다고 볼 밝기
  {"pattern", 80, 80, 0, 255, "cover: pattern below this"},              // 렌즈를 가렸다고 볼 무늬
  {"starttime", 1000, 1000, 200, 5000, "cover longer than this (ms) to start"}, // 출발하려면 이보다 오래 가림
  {"wait", 1000, 1000, 0, 5000, "start this long (ms) after removing hand"}, // 손을 뗀 뒤 출발까지
  {"stoptime", 300, 300, 100, 2000, "cover this long (ms) to stop while driving"}, // 달리는 중 이만큼 가리면 정지
  {"conf", 0, 0, 0, 95, "stop if confidence below this % (0 = off)"},    // 확신이 이보다 낮으면 세움
};
enum { BRIGHT, PATTERN, START, WAIT, STOP, CONF, SETTING_COUNT };
int &setting(int i) { return settings[i].value; }

#define SUDDEN_MS 1000      // 무늬가 있던 화면이 이 시간 안에 사라져야 손으로 가린 것 (어두운 곳·그림자에서 잘못 멈추지 않게)
#define BOOT_IGNORE_MS 2000 // 켠 뒤 카메라 밝기가 자동으로 맞춰지는 동안은 가림을 보지 않음

#define LED_PIN 33 // 보드 뒷면의 빨간 LED (LOW일 때 켜짐)

Preferences prefs;
bool logEvery = false; // 사진마다 밝기·무늬 출력

ESP32Camera camera;
SmallCNN cnn;

const char commands[] = {'F', 'R', 'L', 'S'}; // 학습할 때의 순서와 같음
const char *names[] = {"Forward", "Right", "Left", "Stop"};

bool ready = false;   // 카메라와 모델이 준비됨
bool driving = false; // 주행 중
unsigned long coverStart = 0; // 렌즈를 가리기 시작한 시각 (0이면 안 가림)
bool startReady = false; // 오래 가려서 손을 떼면 출발함
bool stopHeld = false;   // 멈춘 뒤에는 손을 떼도 출발하지 않음
unsigned long startTime = 0; // 출발할 시각
unsigned long coverFrom = 0; // 이 시각부터 가림을 봄

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);
  Serial1.begin(9600, SERIAL_8N1, COMM_RX_PIN, COMM_TX_PIN);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  WiFi.mode(WIFI_OFF); // 와이파이를 쓰지 않음

  prefs.begin("self_drive", false);
  for (Setting &s : settings) s.value = constrain(prefs.getInt(s.name, s.standard), s.low, s.high);

  Serial.println("\n\n=============== ESP32 Self Driving ===============");
  bool cameraOk = camera.begin(FRAMESIZE_QQVGA, PIXFORMAT_GRAYSCALE); // 이어진 내부 메모리 30KB가 필요해 먼저 켬
  bool modelOk = cnn.begin();
  ready = modelOk && cameraOk;
  if (!modelOk) Serial.println("No model! Upload the firmware with a model from the studio.");
  if (!cameraOk) Serial.println("Camera init FAILED! Check camera module connection.");
  if (ready) {
    Serial.printf("Cover the lens for %.1f s and remove your hand to start. Cover it while driving to stop.\n", setting(START) / 1000.0);
    Serial.println("Serial Monitor commands: go (start), stop, help (settings)");
  }
  showSettings();
  coverFrom = millis() + BOOT_IGNORE_MS;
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
  return bright < setting(BRIGHT) && pattern < setting(PATTERN);
}

// 손으로 가렸는지: 무늬가 있던 화면에서 1초 안에 무늬가 사라지면 가림, 무늬가 돌아오면 뗌
// 가리면 카메라가 밝기를 스스로 올려 밝기가 튀므로 밝기 변화로는 떼었는지 보지 않음
unsigned long lastPattern = 0; // 마지막으로 무늬가 보인 시각
int openCount = 0;             // 가린 뒤 무늬가 보인 사진 수 (한 장은 잡음일 수 있음)
bool handOn = false;
bool handCovered(const uint8_t *photo) {
  if (!isCovered(photo)) {
    lastPattern = millis();
    if (handOn && ++openCount < 2) return true;
    handOn = false;
  } else {
    openCount = 0;
    if (!handOn) handOn = millis() - lastPattern <= SUDDEN_MS;
  }
  return handOn;
}

void checkCover(const uint8_t *photo) {
  if (millis() < coverFrom) { // 켠 직후: 밝기와 무늬 값만 잼
    if (!isCovered(photo)) lastPattern = millis();
    return;
  }
  if (handCovered(photo)) {
    if (!coverStart) coverStart = millis();
    unsigned long covered = millis() - coverStart;
    if (covered >= setting(STOP) && (driving || startTime)) { // 달리는 중에는 바로 멈춤
      driving = false;
      startTime = 0;
      stopHeld = true;
      Serial.println("STOP");
    }
    if (!stopHeld && !startReady && covered > setting(START)) {
      startReady = true;
      Serial.println("Remove your hand to start.");
    }
  } else {
    if (startReady) startTime = millis() + setting(WAIT) + 1; // 0이어도 출발하게 1을 더함
    coverStart = 0;
    startReady = false;
    stopHeld = false;
  }
  if (startTime && millis() > startTime) {
    startTime = 0;
    driving = true;
    Serial.println("GO");
  }
}

void showSettings() {
  Serial.print("[Settings]");
  for (Setting &s : settings) Serial.printf(" %s %d", s.name, s.value);
  Serial.println();
}

void showHelp() {
  Serial.println("--------------------------------------------------");
  Serial.println(" go / stop : start / stop driving");
  Serial.println(" show      : show settings");
  Serial.println(" reset     : restore default settings");
  Serial.println(" log       : print every photo on/off");
  Serial.println(" <name> <value> : change a setting (e.g. pattern 80)");
  for (Setting &s : settings)
    Serial.printf("   %-9s %d~%d (default %d): %s\n", s.name, s.low, s.high, s.standard, s.help);
  Serial.println("--------------------------------------------------");
}

// 「이름 값」 또는 「이름값」으로 설정을 바꿔 보드에 저장
bool changeSetting(const String &input) {
  for (Setting &s : settings) {
    if (!input.startsWith(s.name)) continue;
    String number = input.substring(strlen(s.name));
    number.trim();
    bool ok = number.length() > 0;
    for (unsigned i = 0; i < number.length(); i++) ok = ok && isDigit(number[i]);
    int value = number.toInt();
    if (!ok || value < s.low || value > s.high) {
      Serial.printf("Enter %s %d~%d\n", s.name, s.low, s.high);
      return true;
    }
    s.value = value;
    prefs.putInt(s.name, value);
    showSettings();
    return true;
  }
  return false;
}

void readSerial() {
  if (!Serial.available()) return;
  String input = Serial.readStringUntil('\n');
  input.trim();
  input.toLowerCase();
  if (input.isEmpty()) return;
  if (input == "go") driving = ready;
  else if (input == "stop") driving = false;
  else if (input == "test") testPhoto();
  else if (input == "photo") sendPhoto();
  else if (input == "help") showHelp();
  else if (input == "show") showSettings();
  else if (input == "log") {
    logEvery = !logEvery;
    Serial.println(logEvery ? "Log every photo: ON" : "Log every photo: OFF");
  } else if (input == "reset") {
    for (Setting &s : settings) s.value = s.standard;
    prefs.clear();
    showSettings();
  } else if (!changeSetting(input)) Serial.println("Unknown command. Type help.");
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

  bool sure = cnn.result[best] * 100 >= setting(CONF); // 확신이 낮으면 세움
  Serial1.println(driving && sure ? commands[best] : 'S');

  // 주행 중에는 계속 켜짐, 손을 떼면 출발할 때와 출발 직전에는 깜빡임
  digitalWrite(LED_PIN, startReady || startTime ? millis() / 100 % 2 : !driving);

  if (logEvery || millis() - lastPrint > 500) {
    lastPrint = millis();
    Serial.printf("%s | %s %.0f%% | %lu ms | %.1f fps | bright %d pattern %d%s\n", driving ? "DRIVE" : "WAIT", names[best],
                  cnn.result[best] * 100, spent, 1000.0 / (millis() - lastPhoto), bright, pattern, handOn ? " | covered" : "");
  }
  lastPhoto = millis();
}
