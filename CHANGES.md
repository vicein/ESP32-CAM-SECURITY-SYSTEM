# Changes from the HC-SR04 version

- Removed HC-SR04 sensor pins, distance reads, distance thresholds, and resistor-divider wiring.
- Added camera-frame motion detection using JPEG decode and sampled luminance comparison.
- Added authenticated outbound WebSocket frame relay to the Render backend.
- Added Render login-protected live dashboard and device status.
- Kept optional Telegram photo alerts.
- Kept a local `/`, `/capture`, and `/status` endpoint on the ESP32-CAM.
