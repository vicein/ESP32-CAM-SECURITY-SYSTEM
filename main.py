import asyncio
import hmac
import json
import os
import time
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, WebSocket, WebSocketDisconnect, Request, Form, HTTPException
from fastapi.responses import HTMLResponse, RedirectResponse, StreamingResponse, JSONResponse
from fastapi.staticfiles import StaticFiles
from itsdangerous import URLSafeTimedSerializer, BadSignature, SignatureExpired

APP_DIR = Path(__file__).parent
STATIC_DIR = APP_DIR / "static"

DEVICE_TOKEN = os.getenv("DEVICE_TOKEN", "")
VIEWER_PASSWORD = os.getenv("VIEWER_PASSWORD", "")
SESSION_SECRET = os.getenv("SESSION_SECRET", "")
SESSION_COOKIE = "cam_session"
SESSION_MAX_AGE = 60 * 60 * 24 * 7

app = FastAPI(title="ESP32-CAM Security Dashboard")
serializer = URLSafeTimedSerializer(SESSION_SECRET or "unsafe-development-secret")

latest_frame: Optional[bytes] = None
last_frame_at: Optional[float] = None
device_connected = False
motion_detected = False
last_motion_at: Optional[float] = None
last_motion_message = "No motion detected"
motion_event_count = 0
viewers: set[WebSocket] = set()
frame_condition = asyncio.Condition()


def config_ok():
    return bool(DEVICE_TOKEN and VIEWER_PASSWORD and SESSION_SECRET)


def valid_session(request: Request) -> bool:
    token = request.cookies.get(SESSION_COOKIE)
    if not token or not SESSION_SECRET:
        return False
    try:
        data = serializer.loads(token, max_age=SESSION_MAX_AGE)
        return data.get("role") == "viewer"
    except (BadSignature, SignatureExpired):
        return False


def websocket_session_ok(ws: WebSocket) -> bool:
    token = ws.cookies.get(SESSION_COOKIE)
    if not token or not SESSION_SECRET:
        return False
    try:
        data = serializer.loads(token, max_age=SESSION_MAX_AGE)
        return data.get("role") == "viewer"
    except (BadSignature, SignatureExpired):
        return False


@app.get("/health")
async def health():
    return {"ok": True, "configured": config_ok()}


@app.get("/", response_class=HTMLResponse)
async def home(request: Request):
    if not valid_session(request):
        return RedirectResponse("/login", status_code=303)
    return (STATIC_DIR / "dashboard.html").read_text(encoding="utf-8")


@app.get("/login", response_class=HTMLResponse)
async def login_page():
    return (STATIC_DIR / "login.html").read_text(encoding="utf-8")


@app.post("/login")
async def login(password: str = Form(...)):
    if not config_ok():
        raise HTTPException(503, "Set DEVICE_TOKEN, VIEWER_PASSWORD and SESSION_SECRET in Render.")
    if not hmac.compare_digest(password, VIEWER_PASSWORD):
        return HTMLResponse((STATIC_DIR / "login.html").read_text(encoding="utf-8").replace(
            "<!--ERROR-->", "<p class='error'>Incorrect password.</p>"), status_code=401)
    response = RedirectResponse("/", status_code=303)
    token = serializer.dumps({"role": "viewer"})
    response.set_cookie(
        SESSION_COOKIE, token, httponly=True, secure=True, samesite="lax",
        max_age=SESSION_MAX_AGE, path="/"
    )
    return response


@app.post("/logout")
async def logout():
    response = RedirectResponse("/login", status_code=303)
    response.delete_cookie(SESSION_COOKIE, path="/")
    return response


@app.get("/api/status")
async def status(request: Request):
    if not valid_session(request):
        raise HTTPException(401, "Login required")
    age = round(time.time() - last_frame_at, 1) if last_frame_at else None
    return {
        "device_connected": device_connected,
        "frame_age_seconds": age,
        "motion_detected": motion_detected,
        "last_motion_at": last_motion_at,
        "last_motion_message": last_motion_message,
        "motion_event_count": motion_event_count,
    }


@app.get("/stream.mjpg")
async def stream(request: Request):
    if not valid_session(request):
        raise HTTPException(401, "Login required")

    async def generator():
        boundary = b"--frame\r\n"
        last_sent = 0.0
        while True:
            if await request.is_disconnected():
                break
            frame = latest_frame
            stamp = last_frame_at or 0.0
            if frame is not None and stamp != last_sent:
                last_sent = stamp
                yield boundary
                yield b"Content-Type: image/jpeg\r\n"
                yield f"Content-Length: {len(frame)}\r\n\r\n".encode()
                yield frame
                yield b"\r\n"
            else:
                await asyncio.sleep(0.08)

    return StreamingResponse(generator(), media_type="multipart/x-mixed-replace; boundary=frame")


@app.websocket("/ws/device")
async def device_socket(ws: WebSocket):
    global device_connected, latest_frame, last_frame_at
    global motion_detected, last_motion_at, last_motion_message, motion_event_count

    await ws.accept()
    authenticated = False
    try:
        first = await asyncio.wait_for(ws.receive_text(), timeout=10)
        try:
            auth = json.loads(first)
        except json.JSONDecodeError:
            auth = {}
        token = str(auth.get("token", ""))
        if auth.get("type") != "auth" or not DEVICE_TOKEN or not hmac.compare_digest(token, DEVICE_TOKEN):
            await ws.send_text('{"error":"unauthorized"}')
            await ws.close(code=1008)
            return

        authenticated = True
        device_connected = True
        await ws.send_text('{"authenticated":true}')
        while True:
            message = await ws.receive()
            if message.get("bytes") is not None:
                frame = message["bytes"]
                if len(frame) > 2_000_000:
                    continue
                latest_frame = frame
                last_frame_at = time.time()
                async with frame_condition:
                    frame_condition.notify_all()
            elif message.get("text") is not None:
                try:
                    event = json.loads(message["text"])
                except json.JSONDecodeError:
                    continue
                if event.get("type") == "motion":
                    motion_detected = bool(event.get("detected"))
                    last_motion_message = str(event.get("message", "Motion event"))[:160]
                    if motion_detected:
                        last_motion_at = time.time()
                        motion_event_count += 1
    except (WebSocketDisconnect, asyncio.TimeoutError):
        pass
    finally:
        if authenticated:
            device_connected = False


@app.websocket("/ws/viewer")
async def viewer_socket(ws: WebSocket):
    if not websocket_session_ok(ws):
        await ws.close(code=1008)
        return
    await ws.accept()
    viewers.add(ws)
    try:
        while True:
            await ws.receive_text()
    except WebSocketDisconnect:
        pass
    finally:
        viewers.discard(ws)
