import asyncio
import hmac
import json
import os
import time
import uuid
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, WebSocket, WebSocketDisconnect, Request, Form, HTTPException, UploadFile, File
from fastapi.responses import HTMLResponse, RedirectResponse, StreamingResponse, Response, FileResponse
from itsdangerous import URLSafeTimedSerializer, BadSignature, SignatureExpired

BASE = Path(__file__).parent
STATIC = BASE / "static"
DEVICE_TOKEN = os.getenv("DEVICE_TOKEN", "")
VIEWER_PASSWORD = os.getenv("VIEWER_PASSWORD", "")
SESSION_SECRET = os.getenv("SESSION_SECRET", "")
COOKIE = "cam_session"
SESSION_AGE = 7 * 24 * 60 * 60
serializer = URLSafeTimedSerializer(SESSION_SECRET or "development-only-secret")
app = FastAPI(title="ESP32-CAM Security Dashboard")

latest_frame: Optional[bytes] = None
last_frame_at: Optional[float] = None
device_connected = False
motion_enabled = True
motion_detected = False
motion_sensitivity = 9
motion_confirm_frames = 3
motion_cooldown_seconds = 20
last_motion_at: Optional[float] = None
motion_events = 0
last_device_message = "Waiting for camera"
last_command_ack = "No commands sent"
device_queue: Optional[asyncio.Queue] = None
active_device_ws: Optional[WebSocket] = None
frame_condition = asyncio.Condition()

# Recordings are stored locally. On Render Free this storage is ephemeral; use a
# paid service disk mounted at /var/data and set RECORDINGS_DIR=/var/data/recordings
# to keep clips across deploys and restarts.
RECORDINGS_DIR = Path(os.getenv("RECORDINGS_DIR", str(BASE / "recordings"))).expanduser()
MAX_RECORDING_BYTES = 120 * 1024 * 1024
MAX_RECORDINGS_STORAGE_BYTES = int(os.getenv("MAX_RECORDINGS_STORAGE_MB", "512")) * 1024 * 1024
ALLOWED_RECORDING_TYPES = {"video/webm": ".webm", "video/mp4": ".mp4"}


def recording_path(filename: str) -> Path:
    # Never trust a client-supplied path. Accept only generated recording names.
    import re
    if not re.fullmatch(r"jb-cam-[0-9]{13}-[0-9a-f]{8}\.(?:webm|mp4)", filename):
        raise HTTPException(404, "Recording not found")
    return RECORDINGS_DIR / filename


def list_recordings():
    try:
        RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
        files = list(RECORDINGS_DIR.iterdir())
    except OSError:
        return []
    items = []
    for path in files:
        if not path.is_file() or not path.name.startswith("jb-cam-") or path.suffix not in {".webm", ".mp4"}:
            continue
        try:
            stat = path.stat()
        except OSError:
            continue
        items.append({
            "filename": path.name,
            "created_at": stat.st_mtime,
            "size_bytes": stat.st_size,
            "url": f"/api/recordings/{path.name}",
            "download_url": f"/api/recordings/{path.name}/download",
        })
    return sorted(items, key=lambda item: item["created_at"], reverse=True)


def configured() -> bool:
    return bool(DEVICE_TOKEN and VIEWER_PASSWORD and SESSION_SECRET)


def session_valid(request: Request) -> bool:
    value = request.cookies.get(COOKIE)
    if not value or not SESSION_SECRET:
        return False
    try:
        return serializer.loads(value, max_age=SESSION_AGE).get("role") == "viewer"
    except (BadSignature, SignatureExpired):
        return False


def require_session(request: Request):
    if not session_valid(request):
        raise HTTPException(401, "Login required")


def ws_session_valid(ws: WebSocket) -> bool:
    value = ws.cookies.get(COOKIE)
    if not value or not SESSION_SECRET:
        return False
    try:
        return serializer.loads(value, max_age=SESSION_AGE).get("role") == "viewer"
    except (BadSignature, SignatureExpired):
        return False


@app.get("/health")
async def health():
    return {"ok": True, "configured": configured()}


@app.get("/login", response_class=HTMLResponse)
async def login_page():
    return (STATIC / "login.html").read_text(encoding="utf-8")


@app.post("/login")
async def login(password: str = Form(...)):
    if not configured():
        raise HTTPException(503, "Render environment variables are not configured")
    if not hmac.compare_digest(password, VIEWER_PASSWORD):
        html = (STATIC / "login.html").read_text(encoding="utf-8").replace("<!--ERROR-->", "<p class='error'>Incorrect password.</p>")
        return HTMLResponse(html, status_code=401)
    response = RedirectResponse("/", status_code=303)
    response.set_cookie(COOKIE, serializer.dumps({"role": "viewer"}), httponly=True,
                        secure=True, samesite="lax", max_age=SESSION_AGE, path="/")
    return response


@app.post("/logout")
async def logout():
    response = RedirectResponse("/login", status_code=303)
    response.delete_cookie(COOKIE, path="/")
    return response


@app.get("/", response_class=HTMLResponse)
async def dashboard(request: Request):
    if not session_valid(request):
        return RedirectResponse("/login", status_code=303)
    return (STATIC / "dashboard.html").read_text(encoding="utf-8")


@app.get("/api/status")
async def status(request: Request):
    require_session(request)
    age = round(time.time() - last_frame_at, 1) if last_frame_at else None
    return {
        "device_connected": device_connected or (age is not None and age < 5),
        "frame_age_seconds": age,
        "motion_enabled": motion_enabled,
        "motion_detected": motion_detected,
        "motion_sensitivity": motion_sensitivity,
        "motion_confirm_frames": motion_confirm_frames,
        "motion_cooldown_seconds": motion_cooldown_seconds,
        "last_motion_at": last_motion_at,
        "motion_events": motion_events,
        "last_device_message": last_device_message,
        "last_command_ack": last_command_ack,
        "has_frame": latest_frame is not None,
        "recordings_count": len(list_recordings()),
    }


async def queue_command(command: dict) -> str:
    if not device_connected or device_queue is None:
        raise HTTPException(503, "Camera is not connected to Render")
    command_id = uuid.uuid4().hex[:12]
    command["command_id"] = command_id
    await device_queue.put(command)
    return command_id


@app.post("/api/wifi/configure")
async def configure_wifi(request: Request):
    require_session(request)
    data = await request.json()
    ssid = str(data.get("ssid", ""))
    password = str(data.get("password", ""))
    if not ssid.strip() or len(ssid.encode("utf-8")) > 32 or len(password.encode("utf-8")) > 63:
        raise HTTPException(422, "Wi-Fi name is required (maximum 32 bytes); password must be 0–63 bytes")
    command_id = await queue_command({"type": "command", "command": "wifi", "ssid": ssid, "password": password})
    return {"ok": True, "command_id": command_id, "message": "Wi-Fi change sent. The camera will briefly disconnect while it reconnects."}


@app.post("/api/command")
async def command(request: Request):
    global motion_enabled, motion_sensitivity, motion_confirm_frames, motion_cooldown_seconds
    require_session(request)
    data = await request.json()
    kind = data.get("command")
    if kind == "stream":
        enabled = bool(data.get("enabled"))
        command_id = await queue_command({"type": "command", "command": "stream", "enabled": enabled})
        return {"ok": True, "command_id": command_id, "message": "Stream setting sent to camera"}
    if kind == "image":
        brightness = int(data.get("brightness", 0))
        contrast = int(data.get("contrast", 0))
        saturation = int(data.get("saturation", 0))
        quality = int(data.get("quality", 12))
        resolution = str(data.get("resolution", "QVGA")).upper()
        if not (-2 <= brightness <= 2 and -2 <= contrast <= 2 and -2 <= saturation <= 2):
            raise HTTPException(422, "Image controls must be between -2 and 2")
        if not (10 <= quality <= 63):
            raise HTTPException(422, "JPEG quality must be between 10 and 63")
        if resolution not in {"QQVGA", "QVGA", "VGA", "SVGA"}:
            raise HTTPException(422, "Unsupported resolution")
        cid = await queue_command({"type": "command", "command": "image", "brightness": brightness,
                                   "contrast": contrast, "saturation": saturation,
                                   "quality": quality, "resolution": resolution})
        return {"ok": True, "command_id": cid, "message": "Image settings sent to camera"}
    if kind == "zoom":
        factor = float(data.get("factor", 1.0))
        if not (1.0 <= factor <= 3.0):
            raise HTTPException(422, "Zoom must be between 1.0x and 3.0x")
        cid = await queue_command({"type": "command", "command": "zoom", "factor": factor})
        return {"ok": True, "command_id": cid, "message": "Device-side digital crop sent to camera"}
    if kind == "motion":
        enabled = bool(data.get("enabled", True))
        sensitivity = int(data.get("sensitivity", 9))
        confirm = int(data.get("confirm_frames", 3))
        cooldown = int(data.get("cooldown_seconds", 20))
        if not (3 <= sensitivity <= 30 and 1 <= confirm <= 8 and 5 <= cooldown <= 600):
            raise HTTPException(422, "Motion settings are outside allowed limits")
        cid = await queue_command({"type": "command", "command": "motion", "enabled": enabled,
                                   "sensitivity": sensitivity, "confirm_frames": confirm,
                                   "cooldown_seconds": cooldown})
        motion_enabled, motion_sensitivity = enabled, sensitivity
        motion_confirm_frames, motion_cooldown_seconds = confirm, cooldown
        return {"ok": True, "command_id": cid, "message": "Motion settings sent to camera"}
    if kind == "telegram":
        enabled = bool(data.get("enabled"))
        cid = await queue_command({"type": "command", "command": "telegram", "enabled": enabled})
        return {"ok": True, "command_id": cid, "message": "Telegram setting sent to camera"}
    if kind == "snapshot":
        cid = await queue_command({"type": "command", "command": "snapshot"})
        return {"ok": True, "command_id": cid, "message": "Snapshot requested"}
    raise HTTPException(422, "Unknown camera command")


@app.post("/api/snapshot")
async def snapshot(request: Request):
    require_session(request)
    before = last_frame_at or 0.0
    await queue_command({"type": "command", "command": "snapshot"})
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if latest_frame is not None and (last_frame_at or 0.0) > before:
            return Response(latest_frame, media_type="image/jpeg", headers={"Cache-Control": "no-store"})
        await asyncio.sleep(0.08)
    raise HTTPException(504, "Camera did not return a fresh snapshot in time")


@app.post("/api/recordings/upload")
async def upload_recording(request: Request, file: UploadFile = File(...)):
    """Store a browser-recorded WebM/MP4 clip on the service filesystem."""
    require_session(request)
    content_type = (file.content_type or "").split(";", 1)[0].strip().lower()
    extension = ALLOWED_RECORDING_TYPES.get(content_type)
    if not extension:
        await file.close()
        raise HTTPException(415, "Only browser video recordings (WebM or MP4) are accepted")

    try:
        RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
        used_bytes = sum(p.stat().st_size for p in RECORDINGS_DIR.iterdir() if p.is_file())
    except OSError as exc:
        await file.close()
        raise HTTPException(507, "Recording storage cannot be read") from exc
    filename = f"jb-cam-{int(time.time() * 1000)}-{uuid.uuid4().hex[:8]}{extension}"
    destination = recording_path(filename)
    total = 0
    try:
        with destination.open("wb") as output:
            while True:
                chunk = await file.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > MAX_RECORDING_BYTES:
                    raise HTTPException(413, "Recording is too large (maximum 120 MB per clip)")
                if used_bytes + total > MAX_RECORDINGS_STORAGE_BYTES:
                    raise HTTPException(507, "Video gallery storage is full; download or delete old clips")
                output.write(chunk)
        if total < 1024:
            raise HTTPException(422, "Recording is empty or too short")
    except HTTPException:
        destination.unlink(missing_ok=True)
        raise
    except OSError as exc:
        destination.unlink(missing_ok=True)
        raise HTTPException(507, "Recording storage is unavailable or full") from exc
    finally:
        await file.close()

    return {
        "ok": True,
        "message": "Recording saved to the server gallery",
        "recording": {
            "filename": filename,
            "created_at": destination.stat().st_mtime,
            "size_bytes": total,
            "url": f"/api/recordings/{filename}",
            "download_url": f"/api/recordings/{filename}/download",
        },
    }


@app.get("/api/recordings")
async def recordings(request: Request):
    require_session(request)
    return {"recordings": list_recordings()}


@app.get("/api/recordings/{filename}")
async def play_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, headers={"Cache-Control": "private, no-store"})


@app.get("/api/recordings/{filename}/download")
async def download_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, filename=filename,
                        headers={"Cache-Control": "private, no-store"})


@app.delete("/api/recordings/{filename}")
async def delete_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    path.unlink()
    return {"ok": True, "message": "Recording deleted"}

@app.get("/stream.mjpg")
async def stream(request: Request):
    require_session(request)
    async def frames():
        last_stamp = None
        while True:
            if await request.is_disconnected():
                break
            frame, stamp = latest_frame, last_frame_at
            if frame is not None and stamp != last_stamp:
                last_stamp = stamp
                yield b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + str(len(frame)).encode() + b"\r\n\r\n" + frame + b"\r\n"
            else:
                await asyncio.sleep(0.06)
    return StreamingResponse(frames(), media_type="multipart/x-mixed-replace; boundary=frame")


@app.websocket("/ws/device")
async def device_ws(ws: WebSocket):
    global device_connected, device_queue, latest_frame, last_frame_at, active_device_ws
    global motion_detected, last_motion_at, motion_events, last_device_message, last_command_ack
    await ws.accept()
    authenticated = False
    sender_task = None
    local_queue = asyncio.Queue(maxsize=40)
    try:
        first = await asyncio.wait_for(ws.receive_text(), timeout=12)
        try:
            auth = json.loads(first)
        except json.JSONDecodeError:
            auth = {}
        supplied = str(auth.get("token", ""))
        if auth.get("type") != "auth" or not DEVICE_TOKEN or not hmac.compare_digest(supplied, DEVICE_TOKEN):
            await ws.send_text('{"error":"unauthorized"}')
            await ws.close(code=1008)
            return
        old_ws = active_device_ws
        active_device_ws = ws
        if old_ws is not None:
            try:
                await old_ws.close(code=1000)
            except Exception:
                pass
        authenticated = True
        device_queue = local_queue
        device_connected = True
        await ws.send_text('{"authenticated":true}')

        async def sender():
            while True:
                item = await local_queue.get()
                await ws.send_text(json.dumps(item, separators=(",", ":")))

        sender_task = asyncio.create_task(sender())
        while True:
            message = await ws.receive()
            if message.get("type") == "websocket.disconnect":
                break
            if message.get("bytes") is not None:
                blob = message["bytes"]
                if 4 < len(blob) <= 1_500_000:
                    latest_frame = blob
                    last_frame_at = time.time()
                    async with frame_condition:
                        frame_condition.notify_all()
            elif message.get("text") is not None:
                try:
                    event = json.loads(message["text"])
                except json.JSONDecodeError:
                    continue
                event_type = event.get("type")
                if event_type == "motion":
                    motion_detected = bool(event.get("detected"))
                    if motion_detected:
                        last_motion_at = time.time()
                        motion_events += 1
                    last_device_message = str(event.get("message", "Motion status updated"))[:180]
                elif event_type == "ack":
                    last_command_ack = str(event.get("message", event.get("command_id", "Command acknowledged")))[:180]
                    last_device_message = last_command_ack
                elif event_type == "status":
                    last_device_message = str(event.get("message", "Camera online"))[:180]
    except (WebSocketDisconnect, asyncio.TimeoutError, RuntimeError):
        pass
    finally:
        if sender_task:
            sender_task.cancel()
        if authenticated and device_queue is local_queue:
            device_connected = False
            device_queue = None
            active_device_ws = None


@app.websocket("/ws/viewer")
async def viewer_ws(ws: WebSocket):
    if not ws_session_valid(ws):
        await ws.close(code=1008)
        return
    await ws.accept()
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass   return {"ok": True, "command_id": cid, "message": "Snapshot requested"}
    raise HTTPException(422, "Unknown camera command")


@app.post("/api/snapshot")
async def snapshot(request: Request):
    require_session(request)
    before = last_frame_at or 0.0
    await queue_command({"type": "command", "command": "snapshot"})
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        if latest_frame is not None and (last_frame_at or 0.0) > before:
            return Response(latest_frame, media_type="image/jpeg", headers={"Cache-Control": "no-store"})
        await asyncio.sleep(0.08)
    raise HTTPException(504, "Camera did not return a fresh snapshot in time")


@app.post("/api/recordings/upload")
async def upload_recording(request: Request, file: UploadFile = File(...)):
    """Store a browser-recorded WebM/MP4 clip on the service filesystem."""
    require_session(request)
    content_type = (file.content_type or "").split(";", 1)[0].strip().lower()
    extension = ALLOWED_RECORDING_TYPES.get(content_type)
    if not extension:
        await file.close()
        raise HTTPException(415, "Only browser video recordings (WebM or MP4) are accepted")

    try:
        RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
        used_bytes = sum(p.stat().st_size for p in RECORDINGS_DIR.iterdir() if p.is_file())
    except OSError as exc:
        await file.close()
        raise HTTPException(507, "Recording storage cannot be read") from exc
    filename = f"jb-cam-{int(time.time() * 1000)}-{uuid.uuid4().hex[:8]}{extension}"
    destination = recording_path(filename)
    total = 0
    try:
        with destination.open("wb") as output:
            while True:
                chunk = await file.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > MAX_RECORDING_BYTES:
                    raise HTTPException(413, "Recording is too large (maximum 120 MB per clip)")
                if used_bytes + total > MAX_RECORDINGS_STORAGE_BYTES:
                    raise HTTPException(507, "Video gallery storage is full; download or delete old clips")
                output.write(chunk)
        if total < 1024:
            raise HTTPException(422, "Recording is empty or too short")
    except HTTPException:
        destination.unlink(missing_ok=True)
        raise
    except OSError as exc:
        destination.unlink(missing_ok=True)
        raise HTTPException(507, "Recording storage is unavailable or full") from exc
    finally:
        await file.close()

    return {
        "ok": True,
        "message": "Recording saved to the server gallery",
        "recording": {
            "filename": filename,
            "created_at": destination.stat().st_mtime,
            "size_bytes": total,
            "url": f"/api/recordings/{filename}",
            "download_url": f"/api/recordings/{filename}/download",
        },
    }


@app.get("/api/recordings")
async def recordings(request: Request):
    require_session(request)
    return {"recordings": list_recordings()}


@app.get("/api/recordings/{filename}")
async def play_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, headers={"Cache-Control": "private, no-store"})


@app.get("/api/recordings/{filename}/download")
async def download_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, filename=filename,
                        headers={"Cache-Control": "private, no-store"})


@app.delete("/api/recordings/{filename}")
async def delete_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    path.unlink()
    return {"ok": True, "message": "Recording deleted"}

@app.get("/stream.mjpg")
async def stream(request: Request):
    require_session(request)
    async def frames():
        last_stamp = None
        while True:
            if await request.is_disconnected():
                break
            frame, stamp = latest_frame, last_frame_at
            if frame is not None and stamp != last_stamp:
                last_stamp = stamp
                yield b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + str(len(frame)).encode() + b"\r\n\r\n" + frame + b"\r\n"
            else:
                await asyncio.sleep(0.06)
    return StreamingResponse(frames(), media_type="multipart/x-mixed-replace; boundary=frame")


@app.websocket("/ws/device")
async def device_ws(ws: WebSocket):
    global device_connected, device_queue, latest_frame, last_frame_at
    global motion_detected, last_motion_at, motion_events, last_device_message, last_command_ack
    await ws.accept()
    authenticated = False
    sender_task = None
    local_queue = asyncio.Queue(maxsize=40)
    try:
        first = await asyncio.wait_for(ws.receive_text(), timeout=12)
        try:
            auth = json.loads(first)
        except json.JSONDecodeError:
            auth = {}
        supplied = str(auth.get("token", ""))
        if auth.get("type") != "auth" or not DEVICE_TOKEN or not hmac.compare_digest(supplied, DEVICE_TOKEN):
            await ws.send_text('{"error":"unauthorized"}')
            await ws.close(code=1008)
            return
        authenticated = True
        device_queue = local_queue
        device_connected = True
        await ws.send_text('{"authenticated":true}')

        async def sender():
            while True:
                item = await local_queue.get()
                await ws.send_text(json.dumps(item, separators=(",", ":")))

        sender_task = asyncio.create_task(sender())
        while True:
            message = await ws.receive()
            if message.get("bytes") is not None:
                blob = message["bytes"]
                if 4 < len(blob) <= 1_500_000:
                    latest_frame = blob
                    last_frame_at = time.time()
                    async with frame_condition:
                        frame_condition.notify_all()
            elif message.get("text") is not None:
                try:
                    event = json.loads(message["text"])
                except json.JSONDecodeError:
                    continue
                event_type = event.get("type")
                if event_type == "motion":
                    motion_detected = bool(event.get("detected"))
                    if motion_detected:
                        last_motion_at = time.time()
                        motion_events += 1
                    last_device_message = str(event.get("message", "Motion status updated"))[:180]
                elif event_type == "ack":
                    last_command_ack = str(event.get("message", event.get("command_id", "Command acknowledged")))[:180]
                    last_device_message = last_command_ack
                elif event_type == "status":
                    last_device_message = str(event.get("message", "Camera online"))[:180]
    except (WebSocketDisconnect, asyncio.TimeoutError):
        pass
    finally:
        if sender_task:
            sender_task.cancel()
        if authenticated:
            device_connected = False
            if device_queue is local_queue:
                device_queue = None


@app.websocket("/ws/viewer")
async def viewer_ws(ws: WebSocket):
    if not ws_session_valid(ws):
        await ws.close(code=1008)
        return
    await ws.accept()
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass
snapshot in time")


@app.post("/api/recordings/upload")
async def upload_recording(request: Request, file: UploadFile = File(...)):
    """Store a browser-recorded WebM/MP4 clip on the service filesystem."""
    require_session(request)
    content_type = (file.content_type or "").split(";", 1)[0].strip().lower()
    extension = ALLOWED_RECORDING_TYPES.get(content_type)
    if not extension:
        await file.close()
        raise HTTPException(415, "Only browser video recordings (WebM or MP4) are accepted")

    try:
        RECORDINGS_DIR.mkdir(parents=True, exist_ok=True)
        used_bytes = sum(p.stat().st_size for p in RECORDINGS_DIR.iterdir() if p.is_file())
    except OSError as exc:
        await file.close()
        raise HTTPException(507, "Recording storage cannot be read") from exc
    filename = f"jb-cam-{int(time.time() * 1000)}-{uuid.uuid4().hex[:8]}{extension}"
    destination = recording_path(filename)
    total = 0
    try:
        with destination.open("wb") as output:
            while True:
                chunk = await file.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > MAX_RECORDING_BYTES:
                    raise HTTPException(413, "Recording is too large (maximum 120 MB per clip)")
                if used_bytes + total > MAX_RECORDINGS_STORAGE_BYTES:
                    raise HTTPException(507, "Video gallery storage is full; download or delete old clips")
                output.write(chunk)
        if total < 1024:
            raise HTTPException(422, "Recording is empty or too short")
    except HTTPException:
        destination.unlink(missing_ok=True)
        raise
    except OSError as exc:
        destination.unlink(missing_ok=True)
        raise HTTPException(507, "Recording storage is unavailable or full") from exc
    finally:
        await file.close()

    return {
        "ok": True,
        "message": "Recording saved to the server gallery",
        "recording": {
            "filename": filename,
            "created_at": destination.stat().st_mtime,
            "size_bytes": total,
            "url": f"/api/recordings/{filename}",
            "download_url": f"/api/recordings/{filename}/download",
        },
    }


@app.get("/api/recordings")
async def recordings(request: Request):
    require_session(request)
    return {"recordings": list_recordings()}


@app.get("/api/recordings/{filename}")
async def play_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, headers={"Cache-Control": "private, no-store"})


@app.get("/api/recordings/{filename}/download")
async def download_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    media_type = "video/mp4" if path.suffix == ".mp4" else "video/webm"
    return FileResponse(path, media_type=media_type, filename=filename,
                        headers={"Cache-Control": "private, no-store"})


@app.delete("/api/recordings/{filename}")
async def delete_recording(filename: str, request: Request):
    require_session(request)
    path = recording_path(filename)
    if not path.is_file():
        raise HTTPException(404, "Recording not found")
    path.unlink()
    return {"ok": True, "message": "Recording deleted"}

@app.get("/stream.mjpg")
async def stream(request: Request):
    require_session(request)
    async def frames():
        last_stamp = None
        while True:
            if await request.is_disconnected():
                break
            frame, stamp = latest_frame, last_frame_at
            if frame is not None and stamp != last_stamp:
                last_stamp = stamp
                yield b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + str(len(frame)).encode() + b"\r\n\r\n" + frame + b"\r\n"
            else:
                await asyncio.sleep(0.06)
    return StreamingResponse(frames(), media_type="multipart/x-mixed-replace; boundary=frame")


@app.websocket("/ws/device")
async def device_ws(ws: WebSocket):
    global device_connected, device_queue, latest_frame, last_frame_at
    global motion_detected, last_motion_at, motion_events, last_device_message, last_command_ack
    await ws.accept()
    authenticated = False
    sender_task = None
    local_queue = asyncio.Queue(maxsize=40)
    try:
        first = await asyncio.wait_for(ws.receive_text(), timeout=12)
        try:
            auth = json.loads(first)
        except json.JSONDecodeError:
            auth = {}
        supplied = str(auth.get("token", ""))
        if auth.get("type") != "auth" or not DEVICE_TOKEN or not hmac.compare_digest(supplied, DEVICE_TOKEN):
            await ws.send_text('{"error":"unauthorized"}')
            await ws.close(code=1008)
            return
        authenticated = True
        device_queue = local_queue
        device_connected = True
        await ws.send_text('{"authenticated":true}')

        async def sender():
            while True:
                item = await local_queue.get()
                await ws.send_text(json.dumps(item, separators=(",", ":")))

        sender_task = asyncio.create_task(sender())
        while True:
            message = await ws.receive()
            if message.get("bytes") is not None:
                blob = message["bytes"]
                if 4 < len(blob) <= 1_500_000:
                    latest_frame = blob
                    last_frame_at = time.time()
                    async with frame_condition:
                        frame_condition.notify_all()
            elif message.get("text") is not None:
                try:
                    event = json.loads(message["text"])
                except json.JSONDecodeError:
                    continue
                event_type = event.get("type")
                if event_type == "motion":
                    motion_detected = bool(event.get("detected"))
                    if motion_detected:
                        last_motion_at = time.time()
                        motion_events += 1
                    last_device_message = str(event.get("message", "Motion status updated"))[:180]
                elif event_type == "ack":
                    last_command_ack = str(event.get("message", event.get("command_id", "Command acknowledged")))[:180]
                    last_device_message = last_command_ack
                elif event_type == "status":
                    last_device_message = str(event.get("message", "Camera online"))[:180]
    except (WebSocketDisconnect, asyncio.TimeoutError):
        pass
    finally:
        if sender_task:
            sender_task.cancel()
        if authenticated:
            device_connected = False
            if device_queue is local_queue:
                device_queue = None


@app.websocket("/ws/viewer")
async def viewer_ws(ws: WebSocket):
    if not ws_session_valid(ws):
        await ws.close(code=1008)
        return
    await ws.accept()
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass
