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
import os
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
os.environ.setdefault("OPENCV_FFMPEG_CAPTURE_OPTIONS", "rtsp_transport;tcp")

TAPO_FRAME_INTERVAL = 0.1     # ~10 khung/giây gửi cho app
TAPO_MAX_WIDTH = 640          # thu nhỏ để nhẹ băng thông qua Cloudflare
TAPO_JPEG_QUALITY = 70

_tapo = {"thread": None, "stop": None, "sid": -1, "error": None}


def _use_tapo() -> bool:
    return os.getenv("CAMERA_SOURCE", "esp32cam").strip().lower() == "tapo"


def _session_still_streaming() -> bool:
    db = SessionLocal()
    try:
        s = _get_session(db)
        _expire_if_needed(db, s)
        return s.requested_mode == MODE_STREAM
    finally:
        db.close()


def _tapo_worker(stop_event: threading.Event, sid: int) -> None:
    """Đọc RTSP trong luồng riêng, mã hóa JPEG và đặt vào _frame."""
    url = os.getenv("TAPO_RTSP_URL", "")
    cap = None

    try:
        import cv2  # import muộn: server vẫn chạy bình thường nếu không dùng Tapo

        cap = cv2.VideoCapture(url, cv2.CAP_FFMPEG)

        if not cap.isOpened():
            raise RuntimeError(
                "Không mở được luồng RTSP của Tapo "
                "(kiểm tra IP, Camera Account, cùng mạng LAN)"
            )

        last_encode = 0.0
        last_check = 0.0
        fails = 0

        while not stop_event.is_set():
            now = time.monotonic()

            # Mỗi giây kiểm tra lease: hết hạn/đã tắt thì dừng đọc.
            if now - last_check >= 1.0:
                last_check = now

                if not _session_still_streaming():
                    break

            if _frame["session"] != sid:
                break

            ok, frame = cap.read()   # luôn đọc liên tục để không bị trễ hình

            if not ok:
                fails += 1

                if fails > 30:
                    raise RuntimeError("Mất luồng RTSP từ camera Tapo")

                time.sleep(0.05)
                continue

            fails = 0

            if now - last_encode < TAPO_FRAME_INTERVAL:
                continue

            last_encode = now

            h, w = frame.shape[:2]

            if w > TAPO_MAX_WIDTH:
                frame = cv2.resize(
                    frame, (TAPO_MAX_WIDTH, int(h * TAPO_MAX_WIDTH / w))
                )

            ok, buf = cv2.imencode(
                ".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), TAPO_JPEG_QUALITY]
            )

            if ok and _frame["session"] == sid:
                _frame["data"] = buf.tobytes()
                _frame["ts"] = time.time()
                _frame["seq"] += 1

    except Exception as e:  # noqa: BLE001
        _tapo["error"] = str(e)[:200]

    finally:
        if cap is not None:
            cap.release()


def _start_tapo_reader() -> None:
    t = _tapo["thread"]

    if t is not None and t.is_alive():
        if _tapo["sid"] == _frame["session"]:
            return  # đang đọc đúng phiên hiện tại

        _tapo["stop"].set()
        t.join(timeout=3)

    _tapo["error"] = None
    _tapo["sid"] = _frame["session"]
    _tapo["stop"] = threading.Event()

    t = threading.Thread(
        target=_tapo_worker,
        args=(_tapo["stop"], _tapo["sid"]),
        daemon=True,
    )
    _tapo["thread"] = t
    t.start()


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
