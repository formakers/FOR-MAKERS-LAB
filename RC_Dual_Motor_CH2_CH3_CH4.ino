
#include <Arduino.h>
#include <avr/interrupt.h>
#include <util/atomic.h>
#include <avr/wdt.h>

// ============================================
// FOR MAKERS LAB / 21 STAGE ART
// DMD400 2륜 무선 원격제어 최종 버전
// Arduino UNO R3
//
// 전진 / 후진 / 좌회전 / 우회전
// 제자리 회전
// 최대 출력 100%
// 부드러운 가속 및 감속
// 무선 신호 페일세이프
// D5 비상정지 스위치 NC
// ============================================

// 1. 아두이노 핀 설정

const byte STEER_PIN = 2;
const byte DRIVE_PIN = 3;
const byte SPEED_PIN = 4;
const byte ESTOP_PIN = 5;

const byte LEFT_PIN = 8;
const byte RIGHT_PIN = 9;

// 2. 모터 및 조이스틱 방향 설정

const bool LEFT_REVERSE = false;
const bool RIGHT_REVERSE = false;
const bool STEER_REVERSE = false;
const bool SPEED_REVERSE = false;

// 3. 최대 출력 설정

const int MAX_PERCENT = 100;
const int MAX_OFFSET = 450;

// 4. RC 펄스 설정

const int CENTER = 1500;
const int DEADZONE = 40;

// 5. 가속 및 감속 설정

const int ACCEL_STEP = 5;
const int DECEL_STEP = 10;

const unsigned long CONTROL_MS = 20;

// 6. 안전 설정

const unsigned long TIMEOUT = 100000UL;
const unsigned long REARM_TIME = 500000UL;

// 7. 수신기 데이터

volatile uint16_t rx[3] = {0, 0, 0};
volatile uint32_t lastRx[3] = {0, 0, 0};

uint32_t riseTime[3] = {0, 0, 0};

uint8_t previousPins = 0;
uint8_t risingSeen = 0;

// 8. Timer1 모터 출력 데이터

volatile uint16_t leftTicks = 3000;
volatile uint16_t rightTicks = 3000;

uint16_t secondEdge = 0;
uint8_t firstMask = 0;
uint8_t secondMask = 0;

// 9. 현재 모터 출력

int currentLeft = CENTER;
int currentRight = CENTER;

long filteredSpeed = 0;

// 10. 안전 잠금 상태

bool armed = false;
bool neutralTiming = false;

uint32_t neutralStart = 0;

unsigned long lastControl = 0;
unsigned long lastPrint = 0;

// ============================================
// 11. 수신기 PWM 신호 측정
// ============================================

ISR(PCINT2_vect) {

  uint8_t pins = PIND & 0x1C;
  uint8_t changed = pins ^ previousPins;

  previousPins = pins;

  uint32_t now = micros();

  for (byte i = 0; i < 3; i++) {

    uint8_t bit = _BV(i + 2);

    if (!(changed & bit)) continue;

    if (pins & bit) {

      riseTime[i] = now;
      risingSeen |= bit;

    } else if (risingSeen & bit) {

      risingSeen &= ~bit;

      uint32_t width = now - riseTime[i];

      if (width >= 900 && width <= 2200) {

        rx[i] = width;

      } else {

        rx[i] = 0;
      }

      lastRx[i] = now;
    }
  }
}

// ============================================
// 12. Timer1 RC 펄스 출력
// 18ms / 55.6Hz
// ============================================

ISR(TIMER1_COMPA_vect) {

  uint16_t l = leftTicks;
  uint16_t r = rightTicks;

  // D5 비상정지 상태 추가 확인
  // HIGH = 비상정지

  if (PIND & _BV(PD5)) {

    l = 3000;
    r = 3000;
  }

  PORTB |= _BV(PB0) | _BV(PB1);

  secondMask = 0;

  if (abs((int)l - (int)r) <= 32) {

    firstMask = _BV(PB0) | _BV(PB1);
    OCR1B = min(l, r);

  } else if (l < r) {

    firstMask = _BV(PB0);
    secondMask = _BV(PB1);

    OCR1B = l;
    secondEdge = r;

  } else {

    firstMask = _BV(PB1);
    secondMask = _BV(PB0);

    OCR1B = r;
    secondEdge = l;
  }

  TIFR1 = _BV(OCF1B);
  TIMSK1 |= _BV(OCIE1B);
}

// RC 펄스 종료 처리

ISR(TIMER1_COMPB_vect) {

  PORTB &= ~firstMask;

  if (secondMask != 0) {

    if (TCNT1 + 24 >= secondEdge) {

      PORTB &= ~secondMask;
      secondMask = 0;

      TIMSK1 &= ~_BV(OCIE1B);

    } else {

      firstMask = secondMask;
      secondMask = 0;

      OCR1B = secondEdge;
    }

  } else {

    TIMSK1 &= ~_BV(OCIE1B);
  }
}

// ============================================
// 13. 모터 출력 함수
// ============================================

void motorOutput(int left, int right) {

  left = constrain(left, 1050, 1950);
  right = constrain(right, 1050, 1950);

  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {

    leftTicks = left * 2;
    rightTicks = right * 2;
  }
}

// ============================================
// 14. 즉시 중립 명령 함수
// ============================================

void stopMotors() {

  currentLeft = CENTER;
  currentRight = CENTER;

  motorOutput(CENTER, CENTER);
}

// ============================================
// 15. 조이스틱 신호 변환
// -500 ~ +500
// ============================================

int joystick(int pulse) {

  int value = pulse - CENTER;

  if (abs(value) <= DEADZONE) {

    return 0;
  }

  int magnitude =
    constrain(abs(value), DEADZONE, 500);

  int scaled =
    (long)(magnitude - DEADZONE)
    * 500 / (500 - DEADZONE);

  return value > 0 ? scaled : -scaled;
}

// ============================================
// 16. 부드러운 가속 및 감속
// ============================================

int smoothMotor(int current, int target) {

  // 방향 전환 시 중립을 먼저 통과

  if ((current > CENTER && target < CENTER) ||
      (current < CENTER && target > CENTER)) {

    target = CENTER;
  }

  int step = ACCEL_STEP;

  if (abs(target - CENTER) <
      abs(current - CENTER)) {

    step = DECEL_STEP;
  }

  if (current < target) {

    return min(current + step, target);
  }

  if (current > target) {

    return max(current - step, target);
  }

  return current;
}

// ============================================
// 17. 초기 설정
// ============================================

void setup() {

  wdt_disable();

  Serial.begin(115200);

  // 수신기 입력 핀

  pinMode(STEER_PIN, INPUT);
  pinMode(DRIVE_PIN, INPUT);
  pinMode(SPEED_PIN, INPUT);

  // 비상정지 스위치
  // D5와 GND 사이에 NC 접점 연결
  // 평상시 LOW
  // 비상정지 HIGH

  pinMode(ESTOP_PIN, INPUT_PULLUP);

  // 모터 출력 핀

  pinMode(LEFT_PIN, OUTPUT);
  pinMode(RIGHT_PIN, OUTPUT);

  pinMode(LED_BUILTIN, OUTPUT);

  digitalWrite(LEFT_PIN, LOW);
  digitalWrite(RIGHT_PIN, LOW);

  noInterrupts();

  // Timer1 CTC 모드
  // 16MHz / 8 = 2MHz
  // 36000 ticks = 18ms

  TCCR1A = 0;
  TCCR1B = 0;

  TCNT1 = 0;

  OCR1A = 35999;
  OCR1B = 3000;

  TIFR1 = _BV(OCF1A) | _BV(OCF1B);
  TIMSK1 = _BV(OCIE1A);

  TCCR1B = _BV(WGM12) | _BV(CS11);

  // 수신기 인터럽트 설정

  previousPins = PIND & 0x1C;

  PCMSK2 = 0x1C;
  PCIFR = _BV(PCIF2);
  PCICR |= _BV(PCIE2);

  interrupts();

  stopMotors();

  delay(2000);

  // 프로그램 멈춤 감시

  wdt_enable(WDTO_250MS);

  Serial.println(F("========================"));
  Serial.println(F("DMD400 SYSTEM READY"));
  Serial.println(F("MAX OUTPUT: 100%"));
  Serial.println(F("Timer1: 55.6Hz"));
  Serial.println(F("EMERGENCY STOP: D5 NC"));
  Serial.println(F("========================"));
}

// ============================================
// 18. 메인 제어 프로그램
// ============================================

void loop() {

  wdt_reset();

  // 수신기 데이터 읽기

  uint16_t input[3];
  uint32_t updated[3];

  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {

    for (byte i = 0; i < 3; i++) {

      input[i] = rx[i];
      updated[i] = lastRx[i];
    }
  }

  uint32_t now = micros();

  // ==========================================
  // 19. 비상정지 스위치 확인
  // ==========================================

  bool estop =
    digitalRead(ESTOP_PIN) == HIGH;

  // ==========================================
  // 20. 무선 수신기 신호 검사
  // ==========================================

  bool valid = true;

  for (byte i = 0; i < 3; i++) {

    if (input[i] == 0 ||
        now - updated[i] >= TIMEOUT) {

      valid = false;
    }
  }

  // ==========================================
  // 21. 조이스틱 및 속도 입력
  // ==========================================

  int steer = joystick(input[0]);
  int drive = joystick(input[1]);

  if (STEER_REVERSE) {

    steer = -steer;
  }

  int speed =
    constrain((int)input[2], 1000, 2000)
    - 1000;

  if (SPEED_REVERSE) {

    speed = 1000 - speed;
  }

  // ==========================================
  // 22. 비상정지 및 페일세이프
  // ==========================================

  if (estop || !valid || speed <= 20) {

    armed = false;
    neutralTiming = false;
    filteredSpeed = 0;

  } else if (!armed) {

    // 비상정지 해제 후
    // 조이스틱 중립 0.5초 확인

    if (steer != 0 || drive != 0) {

      neutralTiming = false;

    } else if (!neutralTiming) {

      neutralStart = now;
      neutralTiming = true;

    } else if (now - neutralStart >= REARM_TIME) {

      armed = true;
    }
  }

  // 안전 잠금 상태에서는 중립 명령

  if (!armed) {

    stopMotors();

    digitalWrite(LED_BUILTIN, LOW);
  }

  // ==========================================
  // 23. 좌우 모터 차속 제어
  // ==========================================

  if (armed &&
      millis() - lastControl >= CONTROL_MS) {

    lastControl = millis();

    // 속도 노브 필터링

    filteredSpeed =
      (filteredSpeed * 3L + speed + 2L) / 4L;

    if (abs(filteredSpeed - speed) <= 2) {

      filteredSpeed = speed;
    }

    int left = drive;
    int right = drive;

    // ----------------------------------------
    // 제자리 좌우 회전
    // ----------------------------------------

    if (drive == 0) {

      left = steer;
      right = -steer;

    // ----------------------------------------
    // 전진 중 좌우 조향
    // ----------------------------------------

    } else if (drive > 0) {

      if (steer > 0) {

        // 전진 중 우회전

        right =
          (long)drive * (500 - steer) / 500L;

      } else if (steer < 0) {

        // 전진 중 좌회전

        left =
          (long)drive * (500 + steer) / 500L;
      }

    // ----------------------------------------
    // 후진 중 좌우 조향
    // 차체 회전 방향 기준
    // ----------------------------------------

    } else {

      if (steer > 0) {

        left =
          (long)drive * (500 - steer) / 500L;

      } else if (steer < 0) {

        right =
          (long)drive * (500 + steer) / 500L;
      }
    }

    // ========================================
    // 24. 최대 출력 100%
    // 32비트 연산으로 오버플로 방지
    // ========================================

    int limit =
      (long)MAX_OFFSET * MAX_PERCENT / 100L;

    int leftOffset =
      (long)left * filteredSpeed
      * limit / 500000L;

    int rightOffset =
      (long)right * filteredSpeed
      * limit / 500000L;

    // 모터 방향 반전 설정

    if (LEFT_REVERSE) {

      leftOffset = -leftOffset;
    }

    if (RIGHT_REVERSE) {

      rightOffset = -rightOffset;
    }

    // 목표 출력값 계산

    int targetLeft = CENTER + leftOffset;
    int targetRight = CENTER + rightOffset;

    // 부드러운 가속 및 감속

    currentLeft =
      smoothMotor(currentLeft, targetLeft);

    currentRight =
      smoothMotor(currentRight, targetRight);

    // 최종 출력 직전 비상정지 재확인

    if (digitalRead(ESTOP_PIN) == HIGH) {

      armed = false;
      neutralTiming = false;
      filteredSpeed = 0;

      stopMotors();

      digitalWrite(LED_BUILTIN, LOW);

    } else {

      motorOutput(currentLeft, currentRight);

      digitalWrite(LED_BUILTIN, HIGH);
    }
  }

  // ==========================================
  // 25. 시리얼 모니터 상태 표시
  // ==========================================

  if (millis() - lastPrint >= 200) {

    lastPrint = millis();

    Serial.print(F("D2:"));
    Serial.print(input[0]);

    Serial.print(F(" | D3:"));
    Serial.print(input[1]);

    Serial.print(F(" | D4:"));
    Serial.print(input[2]);

    Serial.print(F(" | SPEED:"));
    Serial.print(speed / 10);
    Serial.print(F("%"));

    Serial.print(F(" | LEFT:"));
    Serial.print(currentLeft);

    Serial.print(F(" | RIGHT:"));
    Serial.print(currentRight);

    Serial.print(F(" | "));

    if (digitalRead(ESTOP_PIN) == HIGH) {

      Serial.println(F("EMERGENCY STOP"));

    } else if (!valid) {

      Serial.println(F("SIGNAL ERROR"));

    } else if (!armed) {

      Serial.println(F("LOCKED"));

    } else {

      Serial.println(F("RUN"));
    }
  }
}
