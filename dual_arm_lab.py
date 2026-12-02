"""FOR MAKERS LAB | XL330 양팔 실습. 기본 실행은 읽기 전용 점검."""
import argparse
import math
import time
from pathlib import Path

from dynamixel_sdk import COMM_SUCCESS, GroupSyncWrite, PacketHandler, PortHandler
from serial import SerialException

# 장치 번호가 바뀌어도 같은 USB 어댑터를 찾기 위한 이름
PORT = ("/dev/serial/by-id/"
        "usb-FTDI_USB__-__Serial_Converter_FTBINA8D-if00-port0")
# 한 행은 (모터 ID, 진폭 도, 시작 위상 도, 회전 방향)이다.
JOINTS = [(4, 20, 0, 1), (1, 5, 0, 1), (2, 20, 90, 1), (3, 20, 180, 1),
          (8, 20, 0, 1), (5, 5, 0, 1), (6, 20, 90, 1), (7, 20, 180, 1)]
BAUD = 1_000_000
DT = 0.05
GOAL = 116


def check(packet, mid, operation, result, error):
    # 먼저 통신 성공을 확인한 다음 모터가 보낸 오류를 확인한다.
    if result != COMM_SUCCESS:
        raise RuntimeError(f"ID {mid} {operation}: {packet.getTxRxResult(result)}")
    if error:
        raise RuntimeError(f"ID {mid} {operation}: {packet.getRxPacketError(error)}")


def read(bus, mid, addr, size):
    port, packet = bus
    method = packet.read1ByteTxRx if size == 1 else packet.read4ByteTxRx
    value, result, error = method(port, mid, addr)
    check(packet, mid, f"읽기({addr})", result, error)
    return value


def write(bus, mid, addr, size, value):
    port, packet = bus
    method = packet.write1ByteTxRx if size == 1 else packet.write4ByteTxRx
    result, error = method(port, mid, addr, value)
    check(packet, mid, f"쓰기({addr})", result, error)


def diagnose(bus):
    # 실패한 ID가 있어도 나머지 ID를 검사한다.
    port, packet = bus
    ok = True
    for mid, *_ in JOINTS:
        model, result, error = packet.ping(port, mid)
        try:
            check(packet, mid, "PING", result, error)
            pos = read(bus, mid, 132, 4)  # 현재 위치
            torque = read(bus, mid, 64, 1)
            print(f"ID {mid} | 모델 {model} | 위치 {pos} | 토크 {torque}")
        except RuntimeError as exc:
            ok = False
            print(exc)
    return ok


def prepare(bus, scale):
    # 여덟 모터 모두 검사한 뒤에만 운동 준비 단계로 넘어간다.
    homes = {}
    for mid, amp, _, _ in JOINTS:
        if read(bus, mid, 11, 1) != 3:
            raise RuntimeError(f"ID {mid}: 위치제어 모드 3 확인")
        drive = read(bus, mid, 10, 1)
        if drive & 4:
            raise RuntimeError(f"ID {mid}: 시간 기반 프로파일 설정 확인")
        if drive & 8:
            raise RuntimeError(f"ID {mid}: 목표 쓰기 자동 토크 활성 설정 확인")
        if read(bus, mid, 64, 1):
            raise RuntimeError(f"ID {mid}: 팔을 받치고 기존 토크 상태 확인")
        home = read(bus, mid, 132, 4)
        lo = read(bus, mid, 52, 4)
        hi = read(bus, mid, 48, 4)
        margin = math.ceil(amp * scale * 4096 / 360)
        if home - margin < lo or home + margin > hi:
            raise RuntimeError(f"ID {mid}: HOME과 허용 범위 확인")
        homes[mid] = home
        print(f"ID {mid} | HOME {home} | 여유 ±{margin}틱 | 제한 {lo}..{hi}")
    return homes


def offset_ticks(t, amp, phase, direction, period):
    # 처음 2초 동안 진폭을 점차 키운다. 시간 t의 단위는 초다.
    ramp = min(1.0, t / 2.0)
    angle = direction * amp * ramp * math.sin(
        2 * math.pi * t / period + math.radians(phase))
    return round(angle * 4096 / 360)


def run_motion(bus, options):
    port, packet = bus
    input("양팔을 받치고 기준 자세에서 움직이지 않게 한 뒤 Enter: ")
    homes = prepare(bus, options.scale)
    input("표시된 HOME 자세를 유지하고 운동 시작은 Enter, 취소는 Ctrl+C: ")
    group = GroupSyncWrite(port, packet, GOAL, 4)
    armed = []
    try:
        for mid in homes:
            write(bus, mid, 112, 4, options.velocity)  # 프로파일 속도
            write(bus, mid, GOAL, 4, homes[mid])       # 시작 목표를 HOME으로
            armed.append(mid)  # 켜기 요청의 응답이 유실돼도 종료 시 해제
            write(bus, mid, 64, 1, 1)
        start = time.monotonic()
        while True:
            t = time.monotonic() - start
            group.clearParam()  # 이전 시각의 데이터를 비운다.
            for mid, amp, phase, direction in JOINTS:
                delta = offset_ticks(t, amp * options.scale, phase,
                                     direction, options.period)
                raw = homes[mid] + delta
                data = list(raw.to_bytes(4, "little"))
                if not group.addParam(mid, data):
                    raise RuntimeError(f"ID {mid}: 목표 등록 실패")
            result = group.txPacket()  # 여덟 목표를 한 패킷으로 전송
            if result != COMM_SUCCESS:
                raise RuntimeError(packet.getTxRxResult(result))
            time.sleep(DT)
    finally:
        for mid in armed:
            try:
                write(bus, mid, 64, 1, 0)
            except (RuntimeError, SerialException, OSError) as exc:
                print(f"토크 해제 확인 필요: ID {mid} | {exc}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="store_true", help="양팔 연속운동")
    parser.add_argument("--port", default=PORT, help="U2D2 장치 경로")
    parser.add_argument("--period", type=float, default=2.0, help="왕복 주기(초)")
    parser.add_argument("--scale", type=float, default=1.0, help="진폭 배율")
    parser.add_argument("--velocity", type=int, default=60, help="속도 RAW")
    args = parser.parse_args()
    # 교재 예제 범위. 무한 속도로 해석되는 RAW 0은 사용하지 않는다.
    if not (math.isfinite(args.period) and args.period >= 1
            and 0 < args.scale <= 1 and 1 <= args.velocity <= 60):
        parser.error("주기 1초 이상, 배율 0 초과~1, 속도 RAW 1~60")
    if not Path(args.port).exists():
        raise SystemExit(f"장치 없음: {args.port}")
    port = PortHandler(args.port)
    packet = PacketHandler(2.0)
    try:
        if not port.openPort() or not port.setBaudRate(BAUD):
            raise RuntimeError("포트 또는 통신 속도 설정 실패")
        bus = port, packet
        if not diagnose(bus):
            raise RuntimeError("응답 실패 ID를 확인하세요.")
        if args.run:
            run_motion(bus, args)
    except KeyboardInterrupt:
        print("사용자 정지")
    except (RuntimeError, OSError, SerialException) as exc:
        raise SystemExit(str(exc)) from exc
    finally:
        if port.is_open:
            port.closePort()


if __name__ == "__main__":
    main()
