# ESP32-CAM Security System

Camera-only DIY security camera for the AI-Thinker ESP32-CAM + OV2640.

## What is included

- `firmware/ESP32_CAM_SECURITY_SYSTEM.ino`: ESP32-CAM firmware.
- `render_backend/`: FastAPI dashboard and authenticated device WebSocket receiver.
- Live MJPEG dashboard at the Render service root (`/`).
- Camera image comparison motion detection.
- Optional Telegram photo alert on confirmed motion.
- Local device status page at `http://ESP32_LOCAL_IP/`.

No HC-SR04, no TRIG/ECHO wires, and no resistor divider are used.

## 1. Create the Render service

1. Create a GitHub repository named `ESP32-CAM-SECURITY-SYSTEM`.
2. Upload the contents of this ZIP so `render_backend/` is at the repository root level.
3. In Render, create a **Web Service** from that repository.
4. Set **Root Directory** to `render_backend`.
5. Build command: `pip install -r requirements.txt`
6. Start command: `uvicorn main:app --host 0.0.0.0 --port $PORT`
7. Add these environment variables:
   - `DEVICE_TOKEN`: a long random secret (at least 32 random characters).
   - `VIEWER_PASSWORD`: your private dashboard password.
   - `SESSION_SECRET`: another long random secret, different from DEVICE_TOKEN.
8. Deploy. Your dashboard URL will be `https://YOUR-SERVICE.onrender.com/`.

Do not publish the three secrets or put them in dashboard HTML.

## 2. Configure the ESP32-CAM

Open `firmware/ESP32_CAM_SECURITY_SYSTEM.ino` in Arduino IDE.

Edit these values near the top:

- `WIFI_SSID`
- `WIFI_PASSWORD`
- `RENDER_HOST`: only the host, e.g. `my-camera.onrender.com`; no `https://`.
- `DEVICE_TOKEN`: exactly the same value as Render's `DEVICE_TOKEN`.
- `TELEGRAM_BOT_TOKEN` and `TELEGRAM_CHAT_ID` (optional).

Install Arduino library **WebSockets** by Markus Sattler (Links2004).
Select **AI Thinker ESP32-CAM** as the board. Use a stable 5V supply with sufficient current.
Upload using your USB-to-serial programmer and the usual ESP32-CAM boot/upload procedure.

## 3. Motion tuning

The firmware samples image brightness at low resolution. Tune these constants near the top:

- `MOTION_DELTA_THRESHOLD`: lower = more sensitive to small brightness changes.
- `MOTION_PERCENT_THRESHOLD`: lower = more sensitive; higher = fewer triggers.
- `MOTION_CONFIRM_FRAMES`: increase to reject brief changes.
- `MOTION_COOLDOWN_MS`: minimum interval between Telegram alerts.

Lighting changes, shadows, and camera vibration can cause false triggers. Aim the camera at a stable scene and tune thresholds after testing.

## 4. Telegram

Create a Telegram bot with BotFather, obtain the bot token, and obtain your chat ID. Put them in the firmware constants. If either is blank, Telegram sending is disabled. The device uses HTTPS with certificate verification disabled (`setInsecure`) for compatibility; this is less secure than certificate pinning.

## 5. Important limitations

- This is a single-device, single-Render-instance relay. Keep the Render service to one instance because frames and connection state are held in memory.
- Render restarts disconnect the camera temporarily; the firmware reconnects.
- Free Render services can sleep when idle. Device WebSocket traffic should keep the service active, but after a restart allow time for the ESP32 to reconnect.
- This starter implementation has not been compiled against your exact Arduino ESP32 core version or tested on your physical board. Compile and test locally before relying on it for security.
- The camera WebSocket stream and motion analysis both use the camera; the firmware serializes frame acquisition. A busy local snapshot request can briefly delay the remote stream.
- Do not expose this as your only security system. It has no battery backup, tamper protection, or guaranteed alert delivery.

## 6. Quick checks

- Open `https://YOUR-SERVICE.onrender.com/health` — should return `{"ok":true,...}`.
- Open the service root and sign in with `VIEWER_PASSWORD`.
- Open Serial Monitor at 115200 baud. Look for `Render device authenticated`.
- When authenticated and sending frames, the dashboard should show Connected and a recent frame age.
