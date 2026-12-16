// FOR MAKERS LAB | 4륜 웜기어 RC 조향 V5.0 교재판
// Arduino UNO (ATmega328P) + CNC Shield V3. 조향 전용.
// 기존 V5 알고리즘 유지, 설명용으로 간결하게 재구성.
#include <Arduino.h>
#include <math.h>
#include <avr/interrupt.h>
#include <util/atomic.h>

const byte CH1=A0, CH2=A1, CH6=A2, CH5=A3;
const byte STEP[4]={2,3,4,12}, DIR[4]={5,6,7,13};
const byte EN=8;
const bool INVERT[4]={false,false,false,false};
const float MOTOR_PULSE=1600.0, GEAR_RATIO=4.0;
const float PULSE_PER_DEG=MOTOR_PULSE*GEAR_RATIO/360.0;
const float WHEELBASE=600.0, TRACK=400.0;
const float MAX_ANGLE=60.0, INPUT_ANGLE=45.0;
const int RC_CENTER=1500, DEAD_BAND=50, CENTER_HYST=10;
const byte FILTER_SIZE=10;
const float ANGLE_HYSTERESIS=1.0;
const unsigned long STEP_INTERVAL=2000, ARM_DELAY=1000;

volatile unsigned long riseTime[4]={}, rxTime[4]={};
volatile unsigned int rxPulse[4]={};
volatile byte previousPins=0, riseSeen=0;
long currentPos[4]={}, targetPos[4]={};
float previousAngle[4]={};
int buffer[FILTER_SIZE]={};
byte filterIndex=0, mode=0, previousMode=0;
long filterSum=0;
bool filterReady=false, outsideCenter=false;
bool signalOK=false, rcEnabled=false, manualStop=false;
bool neutralTiming=false;
unsigned long lastStep=0,lastControl=0,lastPrint=0,neutralStart=0;
int steering=0,throttle=0,modeSignal=0,speedLimit=0,filteredSteering=1500;

// A0~A3의 상승/하강 에지 시간 차를 측정한다.
ISR(PCINT1_vect) {
  byte pins=PINC & 0x0F;
  byte changed=pins ^ previousPins;
  unsigned long now=micros();
  for(byte i=0;i<4;i++) {
    byte mask=1<<i;
    if(!(changed & mask)) continue;
    if(pins & mask) { riseTime[i]=now; riseSeen |= mask; }
    else if(riseSeen & mask) {
      riseSeen &= ~mask;
      unsigned long width=now-riseTime[i];
      if(width>=900 && width<=2100) {
        rxPulse[i]=width; rxTime[i]=now;
      } else rxPulse[i]=0;
    }
  }
  previousPins=pins;
}

// ISR과 공유하는 다중 바이트 값을 원자적으로 복사한다.
int readRC(byte i) {
  unsigned int value; unsigned long time;
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { value=rxPulse[i]; time=rxTime[i]; }
  if(!value || micros()-time>100000UL) return 0;
  return value;
}

// 20ms 주기로 갱신하는 10개 표본 이동평균.
int smoothRC(int value) {
  if(!filterReady) {
    filterSum=0;
    for(byte i=0;i<FILTER_SIZE;i++) { buffer[i]=value; filterSum+=value; }
    filterIndex=0; filterReady=true;
  }
  filterSum-=buffer[filterIndex]; buffer[filterIndex]=value; filterSum+=value;
  filterIndex=(filterIndex+1)%FILTER_SIZE;
  return filterSum/FILTER_SIZE;
}

float getSteeringAngle(int value) {
  int offset=value-RC_CENTER, magnitude=abs(offset);
  if(!outsideCenter && magnitude>DEAD_BAND+CENTER_HYST) outsideCenter=true;
  if(outsideCenter && magnitude<=DEAD_BAND) outsideCenter=false;
  if(!outsideCenter) return 0.0;
  float a=(magnitude-DEAD_BAND)*INPUT_ANGLE/(500.0-DEAD_BAND);
  a=constrain(a,0.0,INPUT_ANGLE);
  return offset<0 ? -a : a;
}

void setAngle(byte motor,float angle,bool force) {
  angle=constrain(angle,-MAX_ANGLE,MAX_ANGLE);
  if(!force && angle!=0.0 && fabs(angle-previousAngle[motor])<ANGLE_HYSTERESIS) return;
  previousAngle[motor]=angle;
  targetPos[motor]=lround(angle*PULSE_PER_DEG);
}
void centerWheels() { for(byte i=0;i<4;i++) setAngle(i,0.0,true); }

// 대칭 4WS: 공통 순간 회전 중심에 맞추어 내/외륜 계산.
void fourWheelSteering(float angle,bool force) {
  if(fabs(angle)<0.5) { centerWheels(); return; }
  float L=WHEELBASE/2.0, W=TRACK/2.0;
  float R=L/tan(fabs(angle)*DEG_TO_RAD);
  float minR=W+L/tan(MAX_ANGLE*DEG_TO_RAD);
  R=max(R,minR);
  float inner=atan(L/(R-W))*RAD_TO_DEG;
  float outer=atan(L/(R+W))*RAD_TO_DEG;
  if(angle>0) {
    setAngle(0,outer,force); setAngle(1,inner,force);
    setAngle(2,-outer,force); setAngle(3,-inner,force);
  } else {
    setAngle(0,-inner,force); setAngle(1,-outer,force);
    setAngle(2,inner,force); setAngle(3,outer,force);
  }
}
void crabSteering(float angle,bool force) {
  for(byte i=0;i<4;i++) setAngle(i,angle,force);
}
void spinSteering(bool force) {
  float a=atan(WHEELBASE/TRACK)*RAD_TO_DEG;
  if(a>MAX_ANGLE) { centerWheels(); return; }
  setAngle(0,a,force); setAngle(1,-a,force);
  setAngle(2,-a,force); setAngle(3,a,force);
}

// 목표 위치까지 한 펄스씩 이동. 엔코더 없는 개루프 제어.
void updateMotors() {
  if(!signalOK || !rcEnabled) return;
  unsigned long now=micros();
  if(now-lastStep<STEP_INTERVAL) return;
  lastStep=now;
  bool moving[4]={}, anyMoving=false;
  for(byte i=0;i<4;i++) {
    if(currentPos[i]==targetPos[i]) continue;
    bool direction=targetPos[i]>currentPos[i];
    digitalWrite(DIR[i],direction ^ INVERT[i]);
    moving[i]=true; anyMoving=true;
    currentPos[i]+=direction ? 1 : -1;
  }
  if(!anyMoving) return;
  delayMicroseconds(10);
  for(byte i=0;i<4;i++) if(moving[i]) digitalWrite(STEP[i],HIGH);
  delayMicroseconds(10);
  for(byte i=0;i<4;i++) digitalWrite(STEP[i],LOW);
}

// 정지는 펄스만 중단. 유지 전류는 차단하지 않는다.
void stopSteering() {
  rcEnabled=false; filterReady=false; outsideCenter=false;
  neutralTiming=false; mode=0; previousMode=0;
  for(byte i=0;i<4;i++) {
    targetPos[i]=currentPos[i]; previousAngle[i]=currentPos[i]/PULSE_PER_DEG;
  }
}
void autoEnableRC() {
  if(manualStop || !signalOK) { neutralTiming=false; return; }
  if(rcEnabled) return;
  bool neutral=abs(steering-RC_CENTER)<=DEAD_BAND &&
               abs(throttle-RC_CENTER)<=DEAD_BAND && modeSignal<1700;
  if(!neutral) { neutralTiming=false; return; }
  if(!neutralTiming) { neutralStart=millis(); neutralTiming=true; }
  if(millis()-neutralStart>=ARM_DELAY) {
    rcEnabled=true; filterReady=false; outsideCenter=false; previousMode=0;
    digitalWrite(EN,LOW); Serial.println(F("AUTO RC ON"));
  }
}
void printStatus() {
  Serial.print(F("CH1:")); Serial.print(steering);
  Serial.print(F(" FILTER:")); Serial.print(filteredSteering);
  Serial.print(F(" CH2:")); Serial.print(throttle);
  Serial.print(F(" CH5:")); Serial.print(modeSignal);
  Serial.print(F(" CH6:")); Serial.print(speedLimit);
  Serial.print(F(" MODE:"));
  if(!signalOK) Serial.print(F("RC ERROR"));
  else if(manualStop) Serial.print(F("MANUAL STOP"));
  else if(!rcEnabled) Serial.print(F("WAIT NEUTRAL"));
  else if(mode==1) Serial.print(F("4WS"));
  else if(mode==2) Serial.print(F("CRAB"));
  else if(mode==3) Serial.print(F("SPIN"));
  Serial.print(F(" RC:")); Serial.print(rcEnabled?F("ON"):F("OFF"));
  Serial.print(F(" ANGLE:"));
  for(byte i=0;i<4;i++) { Serial.print(currentPos[i]/PULSE_PER_DEG,1); Serial.print(' '); }
  Serial.println();
}
void setup() {
  Serial.begin(115200);
  digitalWrite(EN,HIGH); pinMode(EN,OUTPUT);
  pinMode(CH1,INPUT); pinMode(CH2,INPUT); pinMode(CH5,INPUT); pinMode(CH6,INPUT);
  for(byte i=0;i<4;i++) {
    pinMode(STEP[i],OUTPUT); pinMode(DIR[i],OUTPUT);
    digitalWrite(STEP[i],LOW); digitalWrite(DIR[i],LOW);
  }
  noInterrupts();
  previousPins=PINC & 0x0F; PCMSK1 |= 0x0F;
  PCIFR=(1<<PCIF1); PCICR |= (1<<PCIE1);
  interrupts();
  Serial.println(F("FOR MAKERS LAB | STEERING V5.0 READY"));
  Serial.println(F("WAIT FOR RC SIGNAL AND NEUTRAL"));
}
void loop() {
  if(Serial.available()) {
    char cmd=Serial.read();
    if(cmd=='S'||cmd=='s') { manualStop=true; stopSteering(); }
    else if(cmd=='R'||cmd=='r') { manualStop=false; neutralTiming=false; }
  }
  if(millis()-lastControl>=20) {
    lastControl=millis();
    steering=readRC(0); throttle=readRC(1);
    speedLimit=readRC(2); modeSignal=readRC(3);
    signalOK=steering!=0 && throttle!=0 && modeSignal!=0;
    if(!signalOK) stopSteering();
    else {
      autoEnableRC();
      if(rcEnabled) {
        filteredSteering=smoothRC(steering);
        float angle=getSteeringAngle(filteredSteering);
        mode=modeSignal<1300 ? 1 : (modeSignal<1700 ? 2 : 3);
        bool changed=mode!=previousMode;
        if(mode==1) fourWheelSteering(angle,changed);
        else if(mode==2) crabSteering(angle,changed);
        else spinSteering(changed);
        previousMode=mode;
      }
    }
  }
  updateMotors();
  if(millis()-lastPrint>=500) { lastPrint=millis(); printStatus(); }
}
