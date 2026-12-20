// 16,17: 오른쪽 바퀴 / 22,21: 왼쪽 바퀴
const int dcMotors[] = {17, 16, 21, 22};
const int mot_channels[] = {0, 1, 2, 3};
const int mot_freq = 10000; // 10kHz
const int mot_res = 10;     // 10비트 해상도 (0~1023)

const int SPEED_MIN = 256;
const int SPEED_MAX = 1023;

// rc_car_by_serial.ino에 선언된 전역 변수를 가져옴
extern int motorBalance;

// 보드 패키지 3.x는 채널 대신 핀 번호로 출력
void writeMotor(int i, long duty) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(dcMotors[i], duty);
#else
  ledcWrite(mot_channels[i], duty);
#endif
}

void initMotor() {  
  for(int i=0; i < 4; i++) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    // 보드 패키지 3.x: 채널과 핀을 한 번에 설정
    ledcAttachChannel(dcMotors[i], mot_freq, mot_res, mot_channels[i]);
#else
    // 1. 채널 설정
    ledcSetup(mot_channels[i], mot_freq, mot_res);
    // 2. 핀과 채널 연결
    ledcAttachPin(dcMotors[i], mot_channels[i]);
#endif
  }
}

// 밸런스 적용을 위한 내부 헬퍼 함수
long applyBalance(long spd, bool isRight) {
  // 밸런스가 0이면 그대로 반환
  if (motorBalance == 0) return spd;

  // motorBalance > 0 : 오른쪽 우세 (왼쪽 모터 감속)
  if (motorBalance > 0 && !isRight) {
    return spd * (100 - motorBalance) / 100;
  }
  // motorBalance < 0 : 왼쪽 우세 (오른쪽 모터 감속)
  else if (motorBalance < 0 && isRight) {
    return spd * (100 - abs(motorBalance)) / 100;
  }
  
  return spd;
}

void goForward(long spd) {
  if(spd < 0) spd = 0;
  
  // 좌우 속도 각각 계산 (밸런스 적용)
  long spdR = applyBalance(spd, true);
  long spdL = applyBalance(spd, false);

  // 최소 속도 보정 및 최대값 제한
  spdR += SPEED_MIN; if(spdR > SPEED_MAX) spdR = SPEED_MAX;
  spdL += SPEED_MIN; if(spdL > SPEED_MAX) spdL = SPEED_MAX;

  // 오른쪽 바퀴 (채널 0, 1)
  writeMotor(0, SPEED_MAX);       
  writeMotor(1, SPEED_MAX - spdR);
  
  // 왼쪽 바퀴 (채널 2, 3)
  writeMotor(2, SPEED_MAX);       
  writeMotor(3, SPEED_MAX - spdL);
}

void goBackward(long spd) {
  if(spd < 0) spd = 0;

  // 좌우 속도 각각 계산 (밸런스 적용)
  long spdR = applyBalance(spd, true);
  long spdL = applyBalance(spd, false);

  // 최소 속도 보정 및 최대값 제한
  spdR += SPEED_MIN; if(spdR > SPEED_MAX) spdR = SPEED_MAX;
  spdL += SPEED_MIN; if(spdL > SPEED_MAX) spdL = SPEED_MAX;

  // 오른쪽 바퀴 후진
  writeMotor(0, SPEED_MAX - spdR);
  writeMotor(1, SPEED_MAX);
  
  // 왼쪽 바퀴 후진
  writeMotor(2, SPEED_MAX - spdL);
  writeMotor(3, SPEED_MAX);
}

void stopMotor() { 
  for(int i=0; i < 4; i++) {
    writeMotor(i, 0);
  }
}

// 회전은 밸런스 적용 없이 설정된 속도로 강하게 회전
void turnLeft(long spd) {
  if(spd < 0) spd = 0;
  spd += SPEED_MIN;
  if(spd > SPEED_MAX) spd = SPEED_MAX;

  // 오른쪽 전진
  writeMotor(0, SPEED_MAX);
  writeMotor(1, SPEED_MAX - spd);

  // 왼쪽 후진 (제자리 회전)
  writeMotor(2, SPEED_MAX - spd); 
  writeMotor(3, SPEED_MAX);
}

void turnRight(long spd) {
  if(spd < 0) spd = 0;
  spd += SPEED_MIN;
  if(spd > SPEED_MAX) spd = SPEED_MAX;

  // 오른쪽 후진
  writeMotor(0, SPEED_MAX - spd);
  writeMotor(1, SPEED_MAX);

  // 왼쪽 전진
  writeMotor(2, SPEED_MAX);
  writeMotor(3, SPEED_MAX - spd);
}

// ---------------------------------------------------------
// 조이스틱 주행: 좌우 바퀴 속도를 따로 조절
// ---------------------------------------------------------
int accelStep = 100;              // 20ms마다 바뀌는 속도 (클수록 빠르게 반응)
const int ACCEL_INTERVAL = 20;

long targetL = 0, targetR = 0;    // 목표 속도 (-1023 ~ 1023, 음수는 후진)
long currentL = 0, currentR = 0;  // 지금 속도
bool joystickMode = false;
unsigned long lastAccelTime = 0;

// 조이스틱 값(-100 ~ 100)으로 좌우 바퀴의 목표 속도 계산
void setJoystick(long x, long y) {
  x = constrain(x, -100, 100) * SPEED_MAX / 100;
  y = constrain(y, -100, 100) * SPEED_MAX / 100;

  // 후진은 꺾는 방향이 반대. 옆에서 뒤로 갈수록 조금씩 바꿔 갑자기 뒤집히지 않게 함
  if (y < 0 && x != 0) x -= 2 * x * min(abs(y), abs(x)) / abs(x);

  targetL = constrain(y + x, -SPEED_MAX, SPEED_MAX);
  targetR = constrain(y - x, -SPEED_MAX, SPEED_MAX);
  joystickMode = true;
}

// 바퀴 하나를 spd 속도로 회전 (pin1: 전진 핀, pin2: 후진 핀)
void driveWheel(int pin1, int pin2, long spd, bool isRight) {
  long pwm = applyBalance(abs(spd), isRight);
  if (pwm > 0) pwm = SPEED_MIN + pwm * (SPEED_MAX - SPEED_MIN) / SPEED_MAX;
  writeMotor(pin1, spd < 0 ? SPEED_MAX - pwm : SPEED_MAX);
  writeMotor(pin2, spd < 0 ? SPEED_MAX : SPEED_MAX - pwm);
}

// 목표 속도까지 조금씩 가속, 감속
long approach(long current, long target) {
  if (current < target) return min(current + accelStep, target);
  return max(current - accelStep, target);
}

void updateJoystick() {
  if (!joystickMode || millis() - lastAccelTime < ACCEL_INTERVAL) return;
  lastAccelTime = millis();

  currentL = approach(currentL, targetL);
  currentR = approach(currentR, targetR);
  driveWheel(0, 1, currentR, true);
  driveWheel(2, 3, currentL, false);
}

void resetJoystick() {
  joystickMode = false;
  targetL = targetR = currentL = currentR = 0;
}
