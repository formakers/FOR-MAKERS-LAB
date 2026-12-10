/*
 * 21스테이지아트 / formakers | 소형 4륜 스워브 실습
 * Arduino Mega 2560 + 개별 PWM RC 수신기 + MKS STEP/DIR + IBT-2
 * CH1 회전, CH2 전후진, CH5 구동 허가, CH6 출력 상한.
 * 전원 전 네 바퀴를 전방 0°에 맞춘다. 자동 원점 복귀와 실각도
 * 피드백은 없다. 조향 펄스 완료는 실제 바퀴 위치 확인과 다르다.
 * 출고값 ACTIVE_WHEELS = 1: 앞왼쪽 모듈만 시험한다.
 * 네 바퀴 검증 때 4로 변경. CH4 횡이동은 선택 기능이다.
 */

#include <Arduino.h>
#include <math.h>
#include <util/atomic.h>

constexpr uint8_t WHEEL_COUNT = 4;
constexpr uint8_t ACTIVE_WHEELS = 1;   // 앞왼쪽 1개부터, 이후 4로 변경
constexpr bool ENABLE_STRAFE = false; // true: CH4 PWM을 D20에 추가
constexpr int8_t STRAFE_SIGN = 1;    // + 명령이 좌측 이동이 되도록 보정
constexpr uint8_t RC_CHANNEL_COUNT = ENABLE_STRAFE ? 5 : 4;
static_assert(ACTIVE_WHEELS >= 1 && ACTIVE_WHEELS <= WHEEL_COUNT, "Wheel count");
constexpr float WHEELBASE_MM = 240.0f;  // 앞뒤 조향축 사이, 실측값으로 변경
constexpr float TRACK_MM = 200.0f;      // 좌우 조향축 사이, 실측값으로 변경
constexpr float PULSES_PER_TURN = 200.0f * 16.0f * 1.0f;  // 1.8°, MStep 16, 직결
constexpr long STEER_DEADBAND_STEPS = 14;  // 약 1.6°, RC 입력 떨림 완화
constexpr uint16_t STEP_INTERVAL_US = 1800;
constexpr uint8_t STEP_LOW_US = 10;     // COM +5V 공통 애노드 입력
constexpr uint16_t CONTROL_MS = 10;
constexpr uint16_t SETTLE_MS = 100;
constexpr uint32_t RC_TIMEOUT_US = 100000UL;
constexpr uint8_t MAX_PWM = 64;         // 저속 벤치 시험 상한, 64/255
constexpr uint8_t PWM_RAMP = 3;        // 제어 주기당 증가량
constexpr uint8_t RC_PINS[] = {2, 3, 18, 19, 20}; // CH1, CH2, CH5, CH6, 선택 CH4

struct Wheel {
  uint8_t step, dir, rpwm, lpwm, enable;
  int8_t steerSign, driveSign;
  int8_t frontBack, leftRight;
  long position, target;
  uint32_t lastStep;
  int pwm, pwmTarget;
};

// 앞왼쪽, 앞오른쪽, 뒤왼쪽, 뒤오른쪽. EN은 IBT-2의 R_EN/L_EN 공통 제어.
Wheel wheels[] = {
  {22,23, 4, 5,30, 1,1, 1, 1, 0,0,0,0,0},
  {24,25, 6, 7,31, 1,1, 1,-1, 0,0,0,0,0},
  {26,27, 8, 9,32, 1,1,-1, 1, 0,0,0,0,0},
  {28,29,10,11,33, 1,1,-1,-1, 0,0,0,0,0},
};

volatile uint32_t riseUs[RC_CHANNEL_COUNT], receivedUs[RC_CHANNEL_COUNT];
volatile uint16_t rcWidths[RC_CHANNEL_COUNT];
volatile bool sawRise[RC_CHANNEL_COUNT];
bool armReady = false;
bool armed = false;
bool settling = false;
uint32_t settledSince = 0;

void capturePulse(uint8_t channel) {
  const uint32_t now = micros();
  if (digitalRead(RC_PINS[channel]) == HIGH) {
    riseUs[channel] = now;
    sawRise[channel] = true;
  } else if (sawRise[channel]) {
    sawRise[channel] = false;
    const uint32_t width = now - riseUs[channel];
    rcWidths[channel] = (width >= 900 && width <= 2100) ? width : 0;
    receivedUs[channel] = now;
  }
}
void captureCh1() { capturePulse(0); }
void captureCh2() { capturePulse(1); }
void captureCh5() { capturePulse(2); }
void captureCh6() { capturePulse(3); }
void captureCh4() { if (ENABLE_STRAFE) capturePulse(4); }

bool readReceiver(uint16_t values[RC_CHANNEL_COUNT]) {
  uint32_t timestamps[RC_CHANNEL_COUNT];
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    for (uint8_t i = 0; i < RC_CHANNEL_COUNT; ++i) {
      values[i] = rcWidths[i];
      timestamps[i] = receivedUs[i];
    }
  }
  const uint32_t now = micros();
  for (uint8_t i = 0; i < RC_CHANNEL_COUNT; ++i) {
    if (values[i] == 0 || now - timestamps[i] > RC_TIMEOUT_US) return false;
  }
  return true;
}

float stick(uint16_t pulse) {
  // AT9S 실측 예시. 실제 수신기의 중립과 엔드포인트에 맞춰 수정한다.
  constexpr int CENTER = 1494, DEAD = 35, LOW_END = 996, HIGH_END = 1992;
  const int delta = int(pulse) - CENTER;
  if (abs(delta) <= DEAD) return 0.0f;
  const float value = delta > 0 ? float(delta - DEAD) / (HIGH_END - CENTER - DEAD)
                                : float(delta + DEAD) / (CENTER - LOW_END - DEAD);
  return constrain(value, -1.0f, 1.0f);
}

void setDrive(Wheel &wheel, int pwm) {
  if (pwm == wheel.pwm) return;
  const int signedPwm = pwm * wheel.driveSign;
  if (signedPwm == 0) digitalWrite(wheel.enable, LOW);
  // 반대쪽 PWM을 먼저 0으로 떨어뜨린다.
  if (signedPwm >= 0) {
    analogWrite(wheel.lpwm, 0);
    analogWrite(wheel.rpwm, signedPwm);
  } else {
    analogWrite(wheel.rpwm, 0);
    analogWrite(wheel.lpwm, -signedPwm);
  }
  if (signedPwm != 0) digitalWrite(wheel.enable, HIGH);
  wheel.pwm = pwm;
}

void stopDrive() {
  for (uint8_t i = 0; i < ACTIVE_WHEELS; ++i) setDrive(wheels[i], 0);
}

void holdSteering() {
  for (uint8_t i = 0; i < ACTIVE_WHEELS; ++i) {
    wheels[i].target = wheels[i].position;
  }
}

void planMotion(float forward, float left, float turnRight, int limit) {
  const float radius = hypotf(WHEELBASE_MM / 2, TRACK_MM / 2);
  float demand[WHEEL_COUNT];
  float scale = 1.0f;
  for (uint8_t i = 0; i < WHEEL_COUNT; ++i) {
    Wheel &wheel = wheels[i];
    const float x = wheel.frontBack * WHEELBASE_MM / 2;
    const float y = wheel.leftRight * TRACK_MM / 2;
    // 차체 좌표 +x 전방, +y 왼쪽. 오른쪽 회전은 음의 각속도.
    const float vx = forward + turnRight * y / radius;
    const float vy = left - turnRight * x / radius;
    float speed = hypotf(vx, vy);
    if (speed >= 0.002f) {
      float angle = atan2f(vy, vx) * (180.0f / PI);
      // 같은 이동 방향을 ±90° 안의 조향과 DC 역회전으로 표현한다.
      if (angle > 90.0f) {
        angle -= 180.0f;
        speed = -speed;
      } else if (angle < -90.0f) {
        angle += 180.0f;
        speed = -speed;
      }
      const long desired = lroundf(angle * PULSES_PER_TURN / 360.0f);
      if (labs(desired - wheel.target) > STEER_DEADBAND_STEPS) wheel.target = desired;
    } else {
      wheel.target = wheel.position;
      speed = 0;
    }
    demand[i] = speed;
    if (fabsf(speed) > scale) scale = fabsf(speed);
  }
  for (uint8_t i = 0; i < WHEEL_COUNT; ++i) {
    wheels[i].pwmTarget = lroundf(limit * demand[i] / scale);
  }
}

void serviceSteering() {
  for (uint8_t i = 0; i < ACTIVE_WHEELS; ++i) {
    Wheel &wheel = wheels[i];
    const uint32_t now = micros();
    if (wheel.position == wheel.target || now - wheel.lastStep < STEP_INTERVAL_US) continue;
    const int8_t direction = wheel.target > wheel.position ? 1 : -1;
    digitalWrite(wheel.dir, direction * wheel.steerSign > 0 ? LOW : HIGH);
    delayMicroseconds(5);
    digitalWrite(wheel.step, LOW);
    delayMicroseconds(STEP_LOW_US);
    digitalWrite(wheel.step, HIGH);
    wheel.position += direction;
    wheel.lastStep = now;
  }
}

void updateControl(uint32_t now) {
  uint16_t rc[RC_CHANNEL_COUNT];
  if (!readReceiver(rc)) {
    armed = armReady = settling = false;
    stopDrive();
    holdSteering();
    return;
  }

  const float turn = stick(rc[0]);
  const float forward = stick(rc[1]);
  const float left = ENABLE_STRAFE ? STRAFE_SIGN * stick(rc[4]) : 0.0f;
  const bool neutral = turn == 0.0f && forward == 0.0f && left == 0.0f;
  if (rc[2] < 1300) {
    armed = settling = false;
    armReady = neutral;
    stopDrive();
    holdSteering();
    return;
  }

  if (rc[2] <= 1700 || (!armed && (!armReady || !neutral))) {
    armed = armReady = settling = false;
    stopDrive();
    holdSteering();
    return;
  }
  armed = true;

  const int limit = map(constrain(rc[3], 1000, 2000), 1000, 2000, 0, MAX_PWM);
  // 정지 시 조향각을 유지한다. 다음 입력부터 목표각을 갱신한다.
  if (neutral || limit == 0) {
    holdSteering();
    settling = false;
    stopDrive();
    return;
  }
  planMotion(forward, left, turn, limit);

  for (uint8_t i = 0; i < ACTIVE_WHEELS; ++i) {
    const Wheel &wheel = wheels[i];
    if (wheel.position != wheel.target || wheel.pwm * wheel.pwmTarget < 0) {
      settling = false;
      stopDrive();
      return;
    }
  }
  if (!settling) {
    settling = true;
    settledSince = now;
  }
  if (now - settledSince < SETTLE_MS) return;

  for (uint8_t i = 0; i < ACTIVE_WHEELS; ++i) {
    Wheel &wheel = wheels[i];
    const int change = constrain(wheel.pwmTarget - wheel.pwm, -PWM_RAMP, PWM_RAMP);
    setDrive(wheel, wheel.pwm + change);
  }
}

void setup() {
  for (uint8_t i = 0; i < WHEEL_COUNT; ++i) {
    Wheel &wheel = wheels[i];
    digitalWrite(wheel.enable, LOW);
    pinMode(wheel.enable, OUTPUT);
    pinMode(wheel.rpwm, OUTPUT);
    pinMode(wheel.lpwm, OUTPUT);
    analogWrite(wheel.rpwm, 0);
    analogWrite(wheel.lpwm, 0);
    digitalWrite(wheel.step, HIGH);
    digitalWrite(wheel.dir, HIGH);
    pinMode(wheel.step, OUTPUT);
    pinMode(wheel.dir, OUTPUT);
  }
  for (uint8_t i = 0; i < RC_CHANNEL_COUNT; ++i) pinMode(RC_PINS[i], INPUT);
  attachInterrupt(digitalPinToInterrupt(RC_PINS[0]), captureCh1, CHANGE);
  attachInterrupt(digitalPinToInterrupt(RC_PINS[1]), captureCh2, CHANGE);
  attachInterrupt(digitalPinToInterrupt(RC_PINS[2]), captureCh5, CHANGE);
  attachInterrupt(digitalPinToInterrupt(RC_PINS[3]), captureCh6, CHANGE);
  if (ENABLE_STRAFE) {
    attachInterrupt(digitalPinToInterrupt(RC_PINS[4]), captureCh4, CHANGE);
  }
}

void loop() {
  static uint32_t lastControl = 0;
  const uint32_t now = millis();
  if (now - lastControl >= CONTROL_MS) {
    lastControl = now;
    updateControl(now);
  }
  if (armed) serviceSteering();
}
