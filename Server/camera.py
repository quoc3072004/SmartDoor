"""
Camera Monitor - Giai đoạn 2: API điều khiển + polling cho ESP32-CAM.

Mô hình hoạt động (lease):
  - App bấm Start  -> server ghi requested_mode = CAMERA_STREAM, cấp "lease" 30 giây.
  - App gửi /camera/heartbeat định kỳ (~10 giây) để gia hạn lease.
  - Lease hết hạn (app đóng đột ngột) hoặc quá MAX_SESSION_SECONDS
    -> server tự đặt requested_mode = QR_SCAN.
  - ESP32-CAM polling /esp32cam/command, nhận "chế độ mong muốn" (không phải lệnh
    dùng một lần) nên mất gói tin cũng không bị lệch trạng thái.
  - ESP32-CAM báo chế độ thực tế qua /esp32cam/ack -> /camera/status trả cả
    requested_mode lẫn actual_mode.

Không import từ main.py (tránh import vòng); các hàm xác thực nhỏ được viết lại ở đây.
"""

import asyncio
import hashlib
import hmac
import importlib
import os
import sys
import threading
import time
from datetime import datetime, timedelta

from fastapi import APIRouter, Depends, Header, HTTPException, Query, Request, status
from fastapi.responses import StreamingResponse
from fastapi.security import HTTPAuthorizationCredentials, HTTPBearer
from pydantic import BaseModel
from sqlalchemy import Column, DateTime, Integer, String
from sqlalchemy.orm import Session
from starlette.concurrency import run_in_threadpool

from auth import SECRET_KEY, verify_token
from database import Base, SessionLocal
from models import AccessLog, User

from pydantic import BaseModel
from typing import Literal
import logging

logger = logging.getLogger("uvicorn.error")

# ======================================================
# CẤU HÌNH
# ======================================================

MODE_QR = "QR_SCAN"
MODE_STREAM = "CAMERA_STREAM"
VALID_MODES = {MODE_QR, MODE_STREAM}

LEASE_SECONDS = 30            # mỗi heartbeat gia hạn thêm tối đa từng này giây
MAX_SESSION_SECONDS = 300     # một phiên giám sát tối đa 5 phút
DEVICE_ONLINE_SECONDS = 20    # quá thời gian này không polling -> coi là offline

# --- Giai đoạn 4: truyền hình ảnh ---
BOUNDARY = "frame"
MAX_FRAME_BYTES = 300_000     # một khung JPEG QVGA chỉ khoảng 5-20 KB
STREAM_TOKEN_SECONDS = 120    # token ngắn hạn để WebView mở /camera/stream
STREAM_IDLE_END_SECONDS = 15  # không có khung mới quá lâu -> đóng luồng

# Khung hình mới nhất nằm trong bộ nhớ của tiến trình.
# Lưu ý: cần chạy uvicorn với 1 worker (mặc định) để các request thấy chung trạng thái này.
_frame = {"data": None, "seq": 0, "ts": 0.0, "session": 0}
_last_seen_write = 0.0


def _clear_frame() -> None:
    """Xóa khung hình và đóng mọi luồng đang xem của phiên cũ."""
    _frame["data"] = None
    _frame["session"] += 1

router = APIRouter(tags=["camera"])
_bearer = HTTPBearer(auto_error=False)


# ======================================================
# MODEL (bảng mới, create_all trong main.py sẽ tự tạo)
# ======================================================

class CameraSession(Base):
    __tablename__ = "camera_sessions"

    id = Column(Integer, primary_key=True, index=True)

    requested_mode = Column(String(20), nullable=False, default=MODE_QR)
    requested_by_user_id = Column(Integer, nullable=True)
    started_at = Column(DateTime, nullable=True)
    lease_expires_at = Column(DateTime, nullable=True)

    actual_mode = Column(String(20), nullable=False, default="UNKNOWN")
    ack_at = Column(DateTime, nullable=True)
    last_error = Column(String(200), nullable=True)

    last_seen = Column(DateTime, nullable=True)
    updated_at = Column(DateTime, nullable=False, default=datetime.now)


# ======================================================
# DEPENDENCIES
# ======================================================

def _get_db():
    db = SessionLocal()
    try:
        yield db
    finally:
        db.close()


def _verify_cam_key(
    x_device_key: str | None = Header(default=None, alias="X-Device-Key"),
):
    expected = os.getenv("ESP32_CAM_KEY", "")

    if not expected:
        raise HTTPException(500, "Server chưa cấu hình ESP32_CAM_KEY")

    if not x_device_key or not hmac.compare_digest(x_device_key, expected):
        raise HTTPException(401, "ESP32-CAM không hợp lệ")


def _load_admin(db: Session, user_id) -> User:
    user = db.query(User).filter(User.id == user_id).first()

    if not user:
        raise HTTPException(401, "Không tìm thấy người dùng")

    if not user.is_active:
        raise HTTPException(403, "Tài khoản đã bị khóa")

    # Muốn cho mọi user xem camera: bỏ kiểm tra role bên dưới.
    if user.role != "admin":
        raise HTTPException(403, "Chỉ quản trị viên được dùng Camera Monitor")

    return user


def _require_admin(
    credentials: HTTPAuthorizationCredentials = Depends(_bearer),
    db: Session = Depends(_get_db),
) -> User:
    if credentials is None:
        raise HTTPException(status.HTTP_401_UNAUTHORIZED, "Thiếu token")

    payload = verify_token(credentials.credentials)

    if not payload:
        raise HTTPException(
            status.HTTP_401_UNAUTHORIZED,
            "Token không hợp lệ hoặc đã hết hạn",
        )

    return _load_admin(db, payload.get("user_id"))


def _sign_stream_token(user_id: int, exp: int) -> str:
    msg = f"camstream:{user_id}:{exp}".encode("utf-8")
    sig = hmac.new(SECRET_KEY.encode("utf-8"), msg, hashlib.sha256).hexdigest()
    return f"{user_id}.{exp}.{sig}"


def _user_id_from_stream_token(token: str) -> int | None:
    try:
        uid_s, exp_s, _sig = token.split(".")
        uid, exp = int(uid_s), int(exp_s)
    except ValueError:
        return None

    if not hmac.compare_digest(_sign_stream_token(uid, exp), token):
        return None

    if exp < time.time():
        return None

    return uid


def _require_admin_stream(
    credentials: HTTPAuthorizationCredentials = Depends(_bearer),
    token: str | None = Query(default=None),
    db: Session = Depends(_get_db),
) -> User:
    """Cho phép Bearer JWT thường, hoặc ?token= ngắn hạn (WebView/thẻ img không gắn được header)."""
    if token:
        uid = _user_id_from_stream_token(token)

        if uid is None:
            raise HTTPException(401, "Stream token không hợp lệ hoặc đã hết hạn")

        return _load_admin(db, uid)

    return _require_admin(credentials, db)


# ======================================================
# HÀM NỘI BỘ
# ======================================================

def _log(db: Session, result: str, message: str, user_id: int | None = None):
    db.add(
        AccessLog(
            user_id=user_id,
            method="CAMERA",
            action="CAMERA",
            result=result,
            message=message,
        )
    )
    db.commit()


def _get_session(db: Session) -> CameraSession:
    s = db.query(CameraSession).first()

    if not s:
        s = CameraSession()
        db.add(s)
        db.commit()
        db.refresh(s)

    return s


def _expire_if_needed(db: Session, s: CameraSession) -> None:
    """Tự trả về QR_SCAN khi lease hết hạn hoặc phiên quá dài."""
    if s.requested_mode != MODE_STREAM:
        return

    now = datetime.now()
    lease_over = s.lease_expires_at is None or now > s.lease_expires_at
    too_long = (
        s.started_at is not None
        and (now - s.started_at).total_seconds() > MAX_SESSION_SECONDS
    )

    if lease_over or too_long:
        s.requested_mode = MODE_QR
        _clear_frame()
        s.updated_at = now
        db.commit()
        _log(
            db,
            "SUCCESS",
            "Camera tự tắt: "
            + ("quá thời gian tối đa" if too_long else "app không còn gia hạn"),
            s.requested_by_user_id,
        )


def _is_online(s: CameraSession) -> bool:
    return (
        s.last_seen is not None
        and (datetime.now() - s.last_seen).total_seconds() <= DEVICE_ONLINE_SECONDS
    )


def _status_payload(s: CameraSession) -> dict:
    if _use_tapo():
        return _status_payload_tapo(s)

    now = datetime.now()
    online = _is_online(s)

    seconds_left = 0
    if s.requested_mode == MODE_STREAM and s.lease_expires_at:
        seconds_left = max(0, int((s.lease_expires_at - now).total_seconds()))

    session_seconds_left = 0
    if s.requested_mode == MODE_STREAM and s.started_at:
        session_seconds_left = max(
            0, int(MAX_SESSION_SECONDS - (now - s.started_at).total_seconds())
        )

    frame_age_ms = None
    if _frame["data"] is not None:
        frame_age_ms = int((time.time() - _frame["ts"]) * 1000)

    if not online:
        state = "offline"
    elif s.requested_mode == MODE_STREAM and s.actual_mode == MODE_STREAM:
        state = "streaming"
    elif s.requested_mode == MODE_STREAM:
        state = "starting"
    elif s.actual_mode == MODE_STREAM:
        state = "stopping"
    else:
        state = "idle"

    return {
        "success": True,
        "source": "esp32cam",
        "state": state,
        "requested_mode": s.requested_mode,
        "actual_mode": s.actual_mode,
        "device_online": online,
        "seconds_left": seconds_left,
        "session_seconds_left": session_seconds_left,
        "frame_age_ms": frame_age_ms,
        "last_error": s.last_error,
    }


# ======================================================
# NGUỒN HÌNH TỪ CAMERA TAPO (RTSP)
#   .env:  CAMERA_SOURCE=tapo
#          TAPO_RTSP_URL=rtsp://USER:PASS@192.168.x.x:554/stream2
# ======================================================

# Ép OpenCV/FFmpeg dùng RTSP qua TCP (ổn định hơn UDP trên Wi-Fi).
# nobuffer/low_delay: không gom bộ đệm -> giảm trễ hình (quan trọng cho quét QR).
os.environ.setdefault(
    "OPENCV_FFMPEG_CAPTURE_OPTIONS",
    "rtsp_transport;tcp|fflags;nobuffer|flags;low_delay",
)

TAPO_FRAME_INTERVAL = 0.1     # ~10 khung/giây gửi cho app
TAPO_MAX_WIDTH = 640          # thu nhỏ để nhẹ băng thông qua Cloudflare
TAPO_JPEG_QUALITY = 70

_tapo = {
    "thread": None,
    "stop": None,
    "sid": -1,
    "error": None,
    "persistent": False,   # True: luồng nền chạy liên tục (quét QR)
}

# ======================================================
# TAPO C200 - PAN / TILT CONTROL
# ======================================================

_tapo_ptz_lock = threading.Lock()

# Điều khiển PTZ bằng ONVIF (dùng chung tài khoản camera với RTSP).
#   .env:  TAPO_IP=192.168.x.x
#          TAPO_USERNAME=<tài khoản camera>   TAPO_PASSWORD=<mật khẩu camera>
#          TAPO_ONVIF_PORT=2020               (tùy chọn, mặc định 2020)
#          TAPO_PTZ_INVERT_X=1 / TAPO_PTZ_INVERT_Y=1   (đảo chiều nếu bị ngược)
PTZ_SPEED = 0.5          # tốc độ -1..1
PTZ_SECONDS_PER_STEP = 0.3   # mỗi bước quay bao lâu (giây)

_onvif_ptz = None        # dịch vụ PTZ đã khởi tạo
_onvif_token = None      # profile token


def _env_flag(name: str) -> bool:
    return os.getenv(name, "").strip().lower() in ("1", "true", "yes")


def _get_onvif_ptz():
    """
    Khởi tạo ONVIF một lần và tái sử dụng.
    Chỉ gọi trong threadpool vì thư viện onvif-zeep là đồng bộ.
    """
    global _onvif_ptz, _onvif_token

    ip = os.getenv("TAPO_IP", "").strip()
    username = os.getenv("TAPO_USERNAME", "").strip()
    password = os.getenv("TAPO_PASSWORD", "")
    port = int(os.getenv("TAPO_ONVIF_PORT", "2020"))

    if not ip or not username or not password:
        raise RuntimeError(
            "Thiếu TAPO_IP, TAPO_USERNAME hoặc TAPO_PASSWORD trong .env"
        )

    if _onvif_ptz is None:
        from onvif import ONVIFCamera

        def _connect(adjust_time: bool):
            cam = ONVIFCamera(
                ip, port, username, password, adjust_time=adjust_time
            )
            media = cam.create_media_service()
            ptz = cam.create_ptz_service()
            profile = media.GetProfiles()[0]
            return ptz, profile.token

        logger.info(
            "[TAPO PTZ] Kết nối ONVIF: ip=%s port=%s user=%s",
            ip, port, username,
        )

        try:
            ptz, token = _connect(False)
        except Exception as first_error:
            # Camera và máy chủ lệch giờ làm ONVIF từ chối đăng nhập
            # (WS-Security có dấu thời gian). Thử lại có bù lệch giờ.
            logger.warning(
                "[TAPO PTZ] Kết nối ONVIF thường lỗi (%s: %r), "
                "thử lại với adjust_time=True",
                type(first_error).__name__,
                first_error,
            )
            ptz, token = _connect(True)

        _onvif_ptz = ptz
        _onvif_token = token

        logger.info("[TAPO PTZ] Đã kết nối ONVIF camera %s:%s", ip, port)

    return _onvif_ptz, _onvif_token


def _reset_onvif() -> None:
    global _onvif_ptz, _onvif_token
    _onvif_ptz = None
    _onvif_token = None


def _tapo_move_motor(direction: str, step: int):
    """
    Xoay camera Tapo một bước bằng ONVIF: ContinuousMove rồi Stop.
    Mỗi lần nhấn là một bước ngắn, không xoay liên tục.
    """
    movements = {
        "left": (-PTZ_SPEED, 0.0),
        "right": (PTZ_SPEED, 0.0),
        "up": (0.0, PTZ_SPEED),
        "down": (0.0, -PTZ_SPEED),
    }

    if direction not in movements:
        raise ValueError("Hướng di chuyển không hợp lệ")

    x, y = movements[direction]

    if _env_flag("TAPO_PTZ_INVERT_X"):
        x = -x

    if _env_flag("TAPO_PTZ_INVERT_Y"):
        y = -y

    seconds = PTZ_SECONDS_PER_STEP * step

    with _tapo_ptz_lock:
        last_exc = None

        # Kết nối có thể hỏng: bỏ client cũ, tạo lại và thử thêm một lần.
        for attempt in range(2):
            ptz = None
            token = None

            try:
                ptz, token = _get_onvif_ptz()

                req = ptz.create_type("ContinuousMove")
                req.ProfileToken = token
                req.Velocity = {"PanTilt": {"x": x, "y": y}}

                ptz.ContinuousMove(req)

                try:
                    time.sleep(seconds)
                finally:
                    # Luôn dừng, tránh camera quay mãi nếu có lỗi giữa chừng.
                    ptz.Stop({"ProfileToken": token})

                last_exc = None
                break

            except Exception as e:
                last_exc = e
                _reset_onvif()
                logger.warning(
                    "[TAPO PTZ][ONVIF] Lần %d lỗi (ip=%s port=%s user=%s): %s: %r",
                    attempt + 1,
                    os.getenv("TAPO_IP", ""),
                    os.getenv("TAPO_ONVIF_PORT", "2020"),
                    os.getenv("TAPO_USERNAME", ""),
                    type(e).__name__,
                    e,
                )

        if last_exc is not None:
            if "author" in str(last_exc).lower():
                raise RuntimeError(
                    "ONVIF từ chối đăng nhập (kiểm tra TAPO_USERNAME / "
                    "TAPO_PASSWORD trong .env, và giờ máy chủ so với "
                    f"camera): {last_exc}"
                )

            raise last_exc

    return {
        "success": True,
        "direction": direction,
        "step": step,
        "x": x,
        "y": y,
    }


# ---- Quét QR từ camera Tapo ----
#   .env:  QR_SOURCE=tapo   (bật quét QR bằng camera Tapo)
QR_SCAN_INTERVAL = float(os.getenv("QR_SCAN_INTERVAL", "0.3"))   # giây giữa hai lần dò
QR_COOLDOWN_FAIL = 8.0     # cùng một mã lỗi: bỏ qua trong 8 giây
QR_COOLDOWN_OK = 60.0      # mã vừa mở cửa thành công: bỏ qua trong 60 giây

_qr = {
    "last_token": "",
    "last_time": 0.0,
    "last_result": None,
    "last_at": None,
}


def _use_tapo() -> bool:
    return os.getenv("CAMERA_SOURCE", "tapo").strip().lower() == "tapo"


def _qr_enabled() -> bool:
    return os.getenv("QR_SOURCE", "tapo").strip().lower() == "tapo"


def _session_still_streaming() -> bool:
    db = SessionLocal()
    try:
        s = _get_session(db)
        _expire_if_needed(db, s)
        return s.requested_mode == MODE_STREAM
    finally:
        db.close()


def _make_qr_detector(cv2):
    # Bản Aruco (OpenCV >= 4.8) dò QR tốt hơn; không có thì dùng bản cổ điển.
    cls = getattr(cv2, "QRCodeDetectorAruco", None)
    return cls() if cls is not None else cv2.QRCodeDetector()


# stream1 của Tapo là Full HD+: dò QR trên ảnh lớn rất chậm -> thu nhỏ trước.
QR_DECODE_WIDTH = int(os.getenv("QR_DECODE_WIDTH", "1280"))


def _decode_qr(cv2, detector, frame) -> str | None:
    try:
        h, w = frame.shape[:2]

        if w > QR_DECODE_WIDTH:
            frame = cv2.resize(
                frame,
                (QR_DECODE_WIDTH, int(h * QR_DECODE_WIDTH / w)),
                interpolation=cv2.INTER_AREA,
            )

        gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
        text, _points, _straight = detector.detectAndDecode(gray)
    except cv2.error:
        return None

    text = (text or "").strip()
    return text or None


def _handle_qr_token(token: str) -> None:
    """Đưa mã QR vào đúng hàm /qr/verify của main.py (cùng logic, cùng lịch sử)."""
    now = time.monotonic()

    last_ok = _qr["last_result"] is not None and _qr["last_result"].get("ok")
    cooldown = QR_COOLDOWN_OK if last_ok else QR_COOLDOWN_FAIL

    if token == _qr["last_token"] and now - _qr["last_time"] < cooldown:
        return

    _qr["last_token"] = token
    _qr["last_time"] = now

    if len(token) > 255:
        print("[QR] Bỏ qua: mã quá dài")
        return

    db = SessionLocal()

    try:
        # Nhập muộn để tránh import vòng (main.py import camera.py).
        main_mod = sys.modules.get("main") or importlib.import_module("main")

        result = main_mod.verify_qr(
            main_mod.QRVerifyRequest(token=token, device_id="TAPO_C200"),
            None,   # tham số xác thực khóa thiết bị: gọi nội bộ nên không cần
            db,
        )

        ok = bool(result.get("success"))
        message = str(result.get("message", ""))

    except Exception as e:  # noqa: BLE001
        ok = False
        message = f"Lỗi xử lý QR: {e}"

    finally:
        db.close()

    _qr["last_result"] = {"ok": ok, "message": message}
    _qr["last_at"] = datetime.now().isoformat(timespec="seconds")

    print(f"[QR {datetime.now():%H:%M:%S}] {'OK' if ok else 'TỪ CHỐI'}: {message}")


def _tapo_worker(stop_event: threading.Event, sid: int, persistent: bool) -> None:
    """
    Đọc RTSP trong một luồng riêng.
      - Luôn dò QR nếu QR_SOURCE=tapo.
      - Chỉ mã hóa JPEG phát cho app khi có phiên Camera Monitor đang chạy.
      - persistent=True: chạy mãi và tự kết nối lại; False: dừng khi hết phiên.
    """
    url = os.getenv("TAPO_RTSP_URL", "")
    qr_on = _qr_enabled()

    while not stop_event.is_set():
        cap = None

        try:
            import cv2  # import muộn: server vẫn chạy nếu không dùng Tapo

            cap = cv2.VideoCapture(url, cv2.CAP_FFMPEG)

            try:
                cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)   # chỉ giữ khung mới nhất
            except Exception:  # noqa: BLE001
                pass

            if not cap.isOpened():
                raise RuntimeError(
                    "Không mở được luồng RTSP của Tapo "
                    "(kiểm tra IP, Camera Account, cùng mạng LAN)"
                )

            _tapo["error"] = None

            detector = _make_qr_detector(cv2) if qr_on else None

            last_encode = 0.0
            last_qr = 0.0
            last_check = 0.0
            fails = 0
            viewing = False
            view_sid = sid

            while not stop_event.is_set():
                now = time.monotonic()

                # Hai lần mỗi giây: kiểm tra có ai đang xem không / lease còn không.
                if now - last_check >= 0.5:
                    last_check = now

                    viewing = _use_tapo() and _session_still_streaming()

                    if viewing:
                        view_sid = _frame["session"]
                    elif not persistent:
                        break

                if not persistent and _frame["session"] != sid:
                    break

                ok, frame = cap.read()   # đọc liên tục để hình không bị trễ

                if not ok:
                    fails += 1

                    if fails > 30:
                        raise RuntimeError("Mất luồng RTSP từ camera Tapo")

                    time.sleep(0.05)
                    continue

                fails = 0

                # --- Quét QR ---
                if detector is not None and now - last_qr >= QR_SCAN_INTERVAL:
                    last_qr = now

                    t_dec = time.monotonic()
                    token = _decode_qr(cv2, detector, frame)
                    dec_ms = (time.monotonic() - t_dec) * 1000

                    if dec_ms > 250:
                        print(f"[QR] Cảnh báo: dò QR mất {dec_ms:.0f} ms (hình bị trễ nếu kéo dài)")

                    if token:
                        _handle_qr_token(token)

                # --- Phát hình cho app (chỉ khi có người xem) ---
                if viewing and now - last_encode >= TAPO_FRAME_INTERVAL:
                    last_encode = now

                    h, w = frame.shape[:2]
                    view = frame

                    if w > TAPO_MAX_WIDTH:
                        view = cv2.resize(
                            frame,
                            (TAPO_MAX_WIDTH, int(h * TAPO_MAX_WIDTH / w)),
                        )

                    ok, buf = cv2.imencode(
                        ".jpg",
                        view,
                        [int(cv2.IMWRITE_JPEG_QUALITY), TAPO_JPEG_QUALITY],
                    )

                    if ok and _frame["session"] == view_sid:
                        _frame["data"] = buf.tobytes()
                        _frame["ts"] = time.time()
                        _frame["seq"] += 1

        except Exception as e:  # noqa: BLE001
            _tapo["error"] = str(e)[:200]

        finally:
            if cap is not None:
                cap.release()

        if not persistent:
            break

        stop_event.wait(5)   # mất kết nối: thử lại sau 5 giây


def _start_tapo_reader() -> None:
    """Chế độ theo yêu cầu (khi chưa bật quét QR): chỉ đọc RTSP lúc có người xem."""
    t = _tapo["thread"]

    if t is not None and t.is_alive():
        if _tapo["persistent"]:
            return  # luồng nền (QR) đang đọc, dùng chung cho cả việc xem

        if _tapo["sid"] == _frame["session"]:
            return  # đang đọc đúng phiên hiện tại

        _tapo["stop"].set()
        t.join(timeout=3)

    _tapo["error"] = None
    _tapo["persistent"] = False
    _tapo["sid"] = _frame["session"]
    _tapo["stop"] = threading.Event()

    t = threading.Thread(
        target=_tapo_worker,
        args=(_tapo["stop"], _tapo["sid"], False),
        daemon=True,
    )
    _tapo["thread"] = t
    t.start()


def start_qr_scanner() -> None:
    """Gọi một lần lúc server khởi động (xem main_py_patch.txt)."""
    if not _qr_enabled():
        return

    if not os.getenv("TAPO_RTSP_URL"):
        print("[QR] QR_SOURCE=tapo nhưng thiếu TAPO_RTSP_URL, không quét QR")
        return

    t = _tapo["thread"]

    if t is not None and t.is_alive():
        return

    _tapo["error"] = None
    _tapo["persistent"] = True
    _tapo["sid"] = _frame["session"]
    _tapo["stop"] = threading.Event()

    t = threading.Thread(
        target=_tapo_worker,
        args=(_tapo["stop"], _tapo["sid"], True),
        daemon=True,
    )
    _tapo["thread"] = t
    t.start()

    print("[QR] Đã bật quét QR bằng camera Tapo")


def _status_payload_tapo(s: CameraSession) -> dict:
    now = datetime.now()
    configured = bool(os.getenv("TAPO_RTSP_URL"))
    error = _tapo["error"] if configured else "Server chưa cấu hình TAPO_RTSP_URL"

    frame_age_ms = None
    if _frame["data"] is not None:
        frame_age_ms = int((time.time() - _frame["ts"]) * 1000)

    seconds_left = 0
    session_seconds_left = 0
    if s.requested_mode == MODE_STREAM:
        if s.lease_expires_at:
            seconds_left = max(0, int((s.lease_expires_at - now).total_seconds()))
        if s.started_at:
            session_seconds_left = max(
                0, int(MAX_SESSION_SECONDS - (now - s.started_at).total_seconds())
            )

    if error:
        state = "offline"
    elif s.requested_mode == MODE_STREAM:
        fresh = frame_age_ms is not None and frame_age_ms < 5000
        state = "streaming" if fresh else "starting"
    else:
        state = "idle"

    return {
        "success": True,
        "source": "tapo",
        "state": state,
        "requested_mode": s.requested_mode,
        "actual_mode": s.requested_mode,
        "device_online": not error,
        "seconds_left": seconds_left,
        "session_seconds_left": session_seconds_left,
        "frame_age_ms": frame_age_ms,
        "last_error": error,
        "qr_enabled": _qr_enabled(),
        "qr_last_result": _qr["last_result"],
        "qr_last_at": _qr["last_at"],
    }


# ======================================================
# API CHO APP (admin)
# ======================================================

@router.post("/camera/start")
def camera_start(
    user: User = Depends(_require_admin),
    db: Session = Depends(_get_db),
):
    s = _get_session(db)
    _expire_if_needed(db, s)

    if _use_tapo():
        if not os.getenv("TAPO_RTSP_URL"):
            raise HTTPException(503, "Server chưa cấu hình TAPO_RTSP_URL")
    elif not _is_online(s):
        raise HTTPException(503, "ESP32-CAM đang offline, chưa thể bật giám sát")

    now = datetime.now()

    if s.requested_mode != MODE_STREAM:
        s.requested_mode = MODE_STREAM
        s.requested_by_user_id = user.id
        s.started_at = now
        s.last_error = None
        _log(db, "SUCCESS", f"{user.username} bật Camera Monitor", user.id)

    s.lease_expires_at = min(
        now + timedelta(seconds=LEASE_SECONDS),
        s.started_at + timedelta(seconds=MAX_SESSION_SECONDS),
    )
    s.updated_at = now
    db.commit()

    if _use_tapo():
        _start_tapo_reader()

    return _status_payload(s)


@router.post("/camera/heartbeat")
def camera_heartbeat(
    _: User = Depends(_require_admin),
    db: Session = Depends(_get_db),
):
    """App gọi mỗi ~10 giây khi đang mở màn hình giám sát."""
    s = _get_session(db)
    _expire_if_needed(db, s)

    if s.requested_mode == MODE_STREAM:
        now = datetime.now()
        s.lease_expires_at = min(
            now + timedelta(seconds=LEASE_SECONDS),
            s.started_at + timedelta(seconds=MAX_SESSION_SECONDS),
        )
        s.updated_at = now
        db.commit()

    return _status_payload(s)


@router.post("/camera/stop")
def camera_stop(
    user: User = Depends(_require_admin),
    db: Session = Depends(_get_db),
):
    s = _get_session(db)

    if s.requested_mode == MODE_STREAM:
        s.requested_mode = MODE_QR
        s.updated_at = datetime.now()
        db.commit()
        _clear_frame()
        _log(db, "SUCCESS", f"{user.username} tắt Camera Monitor", user.id)

    return _status_payload(s)


@router.get("/camera/status")
def camera_status(
    _: User = Depends(_require_admin),
    db: Session = Depends(_get_db),
):
    s = _get_session(db)
    _expire_if_needed(db, s)
    return _status_payload(s)

# ======================================================
# API ĐIỀU KHIỂN PAN / TILT TAPO C200
# ======================================================

class TapoMoveRequest(BaseModel):
    direction: Literal["left", "right", "up", "down"]
    step: int = 1


@router.post("/camera/ptz/move")
async def camera_ptz_move(
    data: TapoMoveRequest,
    _: User = Depends(_require_admin),
    db: Session = Depends(_get_db),
):
    if not _use_tapo():
        raise HTTPException(
            409,
            "Điều khiển PTZ chỉ hỗ trợ khi CAMERA_SOURCE=tapo",
        )

    # Chỉ cho phép điều khiển khi Camera Monitor đang bật.
    s = _get_session(db)
    _expire_if_needed(db, s)

    if s.requested_mode != MODE_STREAM:
        raise HTTPException(
            409,
            "Vui lòng bật Camera Monitor trước khi điều khiển camera",
        )

    if data.step < 1 or data.step > 3:
        raise HTTPException(
            400,
            "step phải nằm trong khoảng 1 đến 3",
        )

    try:
        result = await run_in_threadpool(
            _tapo_move_motor,
            data.direction,
            data.step,
        )

        return result

    except HTTPException:
        raise

    except Exception as e:
        logger.exception("[TAPO PTZ] Điều khiển camera thất bại")

        # Không dùng 502/504: Cloudflare sẽ thay bằng trang lỗi HTML riêng
        # và app không đọc được nguyên nhân thật. 424 đi qua nguyên vẹn.
        raise HTTPException(
            status_code=424,
            detail=f"Tapo PTZ error: {type(e).__name__}: {str(e)[:300]}",
        )


# ======================================================
# API CHO ESP32-CAM (X-Device-Key)
# ======================================================

class CamAckRequest(BaseModel):
    mode: str
    error: str | None = None
    free_heap: int | None = None


@router.get("/esp32cam/command")
def esp32cam_command(
    _: None = Depends(_verify_cam_key),
    db: Session = Depends(_get_db),
):
    """ESP32-CAM polling: trả về chế độ mong muốn hiện tại."""
    s = _get_session(db)
    s.last_seen = datetime.now()
    db.commit()

    _expire_if_needed(db, s)

    seconds_left = 0
    if s.requested_mode == MODE_STREAM and s.lease_expires_at:
        seconds_left = max(
            0, int((s.lease_expires_at - datetime.now()).total_seconds())
        )

    return {
        "success": True,
        "mode": MODE_QR if _use_tapo() else s.requested_mode,
        "lease_seconds_left": seconds_left,
    }


@router.post("/esp32cam/ack")
def esp32cam_ack(
    data: CamAckRequest,
    _: None = Depends(_verify_cam_key),
    db: Session = Depends(_get_db),
):
    """ESP32-CAM báo chế độ thực tế sau khi chuyển (hoặc khi khởi động)."""
    if data.mode not in VALID_MODES:
        raise HTTPException(400, "mode không hợp lệ")

    s = _get_session(db)
    now = datetime.now()

    changed = s.actual_mode != data.mode

    s.actual_mode = data.mode
    s.ack_at = now
    s.last_seen = now

    if data.error:
        s.last_error = data.error[:200]

        # Không bật được camera -> hủy yêu cầu để app biết và không retry mãi.
        if s.requested_mode == MODE_STREAM and data.mode != MODE_STREAM:
            s.requested_mode = MODE_QR
            _log(
                db,
                "FAIL",
                f"ESP32-CAM không bật được camera: {s.last_error}",
                s.requested_by_user_id,
            )
    elif data.mode == MODE_STREAM or changed:
        s.last_error = None

    s.updated_at = now
    db.commit()

    if changed and not data.error:
        _log(db, "SUCCESS", f"ESP32-CAM đã chuyển sang {data.mode}")

    return {"success": True, "actual_mode": s.actual_mode}


# ======================================================
# GIAI ĐOẠN 4: NHẬN KHUNG HÌNH TỪ ESP32-CAM VÀ PHÁT MJPEG CHO APP
# ======================================================

def _touch_and_get_mode(db: Session) -> str:
    """Cập nhật last_seen (tối đa 1 lần/giây) và trả về chế độ mong muốn."""
    global _last_seen_write

    s = _get_session(db)

    now_ts = time.time()
    if now_ts - _last_seen_write >= 1.0:
        s.last_seen = datetime.now()
        db.commit()
        _last_seen_write = now_ts

    _expire_if_needed(db, s)

    return s.requested_mode


def _requested_mode(db: Session) -> str:
    s = _get_session(db)
    _expire_if_needed(db, s)
    return s.requested_mode


@router.post("/esp32cam/frame")
async def esp32cam_frame(
    request: Request,
    _: None = Depends(_verify_cam_key),
    db: Session = Depends(_get_db),
):
    """
    ESP32-CAM gửi một khung JPEG thô (Content-Type: image/jpeg).
    Phản hồi trả luôn chế độ mong muốn, nên khi đang stream thiết bị
    không cần polling riêng.
    """
    if _use_tapo():
        # Hình lấy từ Tapo, ESP32-CAM không được phép chuyển sang stream.
        return {"success": True, "mode": MODE_QR}

    length = request.headers.get("content-length")

    try:
        if length and int(length) > MAX_FRAME_BYTES:
            raise HTTPException(413, "Khung hình quá lớn")
    except ValueError:
        raise HTTPException(400, "Content-Length không hợp lệ")

    data = await request.body()
    mode = await run_in_threadpool(_touch_and_get_mode, db)

    if mode != MODE_STREAM:
        # Không còn phiên giám sát: bỏ khung, báo thiết bị quay về QR.
        return {"success": True, "mode": mode}

    if len(data) > MAX_FRAME_BYTES or len(data) < 100 or data[:2] != b"\xff\xd8":
        raise HTTPException(400, "Khung hình không phải JPEG hợp lệ")

    _frame["data"] = data
    _frame["seq"] += 1
    _frame["ts"] = time.time()

    return {"success": True, "mode": mode}


@router.post("/camera/stream-token")
def camera_stream_token(user: User = Depends(_require_admin)):
    """Cấp token ngắn hạn để WebView mở /camera/stream?token=..."""
    exp = int(time.time()) + STREAM_TOKEN_SECONDS

    return {
        "success": True,
        "token": _sign_stream_token(user.id, exp),
        "expires_in": STREAM_TOKEN_SECONDS,
    }


async def _mjpeg_generator(request: Request, session_id: int):
    last_seq = 0
    last_new = time.monotonic()

    while True:
        if _frame["session"] != session_id:
            break  # phiên đã bị tắt hoặc hết hạn

        if await request.is_disconnected():
            break

        data = _frame["data"]

        if data is not None and _frame["seq"] != last_seq:
            last_seq = _frame["seq"]
            last_new = time.monotonic()

            yield (
                b"--" + BOUNDARY.encode() + b"\r\n"
                b"Content-Type: image/jpeg\r\n"
                b"Content-Length: " + str(len(data)).encode() + b"\r\n\r\n"
                + data + b"\r\n"
            )
        else:
            if time.monotonic() - last_new > STREAM_IDLE_END_SECONDS:
                break

            await asyncio.sleep(0.03)


@router.get("/camera/stream")
async def camera_stream(
    request: Request,
    _: User = Depends(_require_admin_stream),
    db: Session = Depends(_get_db),
):
    mode = await run_in_threadpool(_requested_mode, db)

    if mode != MODE_STREAM:
        raise HTTPException(409, "Camera chưa được bật")

    return StreamingResponse(
        _mjpeg_generator(request, _frame["session"]),
        media_type=f"multipart/x-mixed-replace; boundary={BOUNDARY}",
        headers={
            "Cache-Control": "no-store, no-cache, must-revalidate",
            "Pragma": "no-cache",
            "X-Accel-Buffering": "no",
        },
    )
