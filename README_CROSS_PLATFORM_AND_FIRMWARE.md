# NAVIS – Cross-Platform Mobile Support (Android & iOS) & Smart ESP32 Multi-Device System

This document outlines the architecture, configuration, deployment, and testing instructions for:
1. **Cross-Platform Mobile Application** (Android & iOS via Capacitor).
2. **Smart ESP32 Multi-Device Connectivity with Automatic Controller Handover** (Option B).

---

## 1. Architectural Overview

```
                                  ┌─────────────────────────────┐
                                  │      NAVIS ESP32 Robot      │
                                  │   (WebSockets on Port 81)   │
                                  │  - Client Registry (Max 4)  │
                                  │  - Active Controller Slot   │
                                  │  - RSSI Signal Monitor      │
                                  │  - Auto Handover Logic      │
                                  └──────────────┬──────────────┘
                                                 │
                  ┌──────────────────────────────┼──────────────────────────────┐
                  │ (Active Controller)          │ (Waiting Mode)               │ (Waiting Mode)
                  ▼                              ▼                              ▼
     ┌─────────────────────────┐    ┌─────────────────────────┐    ┌─────────────────────────┐
     │  Phone 1 (Android/iOS)  │    │  Phone 2 (Android/iOS)  │    │  Phone 3 (Android/iOS)  │
     │  - Sends Servo Commands │    │  - Commands Rejected    │    │  - Commands Rejected    │
     │  - Periodic Ping (RSSI) │    │  - Periodic Ping (RSSI) │    │  - Periodic Ping (RSSI) │
     │  - Active Green Badge   │    │  - Waiting Orange Badge │    │  - Waiting Orange Badge │
     └─────────────────────────┘    └─────────────────────────┘    └─────────────────────────┘
                  │                              ▲
                  │  (Signal drops < -75 dBm     │
                  │   for 10s or Disconnects)    │
                  └──────────────────────────────┘
                    Automatic Controller Handover
```

---

## 2. Change 1: Cross-Platform Mobile Application (Android & iOS)

### Key Capabilities Added
1. **Capacitor Integration**: Added `@capacitor/core`, `@capacitor/android`, `@capacitor/ios`, `@capacitor/network`, `@capacitor/status-bar`.
2. **Microphone Permissions**:
   - **Android**: `RECORD_AUDIO`, `MODIFY_AUDIO_SETTINGS` in `AndroidManifest.xml` with automatic WebChromeClient permission grant.
   - **iOS**: `NSMicrophoneUsageDescription` in `Info.plist` for voice commands and continuous speech recognition.
3. **Local Wi-Fi & WebSocket Permissions**:
   - **Android**: `android:usesCleartextTraffic="true"`, `ACCESS_NETWORK_STATE`, `ACCESS_WIFI_STATE`, `ACCESS_FINE_LOCATION`.
   - **iOS**: `NSLocalNetworkUsageDescription`, `NSBonjourServices` (`_http._tcp`, `_ws._tcp`), and `NSAppTransportSecurity` allowing local cleartext HTTP/WS.
4. **iOS Wi-Fi Handling**:
   - iOS does not permit apps to silently switch Wi-Fi networks in the background without explicit user permission.
   - The app detects iOS and displays an integrated, dismissible banner instructing the user to connect to the robot's Wi-Fi network via **iOS Settings → Wi-Fi**.
5. **Reconnection & Network Switching**:
   - Automatic retry and graceful degradation to Chat Only mode if ESP32 is offline or unreachable.

---

## 3. Change 2: ESP32 Multi-Device Connectivity & Smart Controller Handover

### A. Multi-Device Registry
- Up to **4 phones** can connect to the ESP32 Wi-Fi & WebSocket simultaneously.
- Each phone receives a unique `clientId` generated on the client and stored in `localStorage`.
- Each client has its own independent WebSocket slot and state in the firmware:
  ```cpp
  struct ClientInfo {
      bool connected;
      uint8_t wsNum;
      String clientId;
      String sessionToken;
      int8_t rssi;
      unsigned long lastRssiTime;
      unsigned long lastCmdTime;
      bool isController;
      unsigned long outOfRangeStart;
  };
  ```

### B. Single Active Controller (Option B) Logic
1. The **first phone** to connect and register becomes the **Active Controller**.
2. Any subsequent phones that connect enter **Waiting Mode**.
3. Only the active controller can send movement/servo commands.
4. If a waiting device attempts to send commands, the ESP32 rejects them (`{"type":"commandRejected","reason":"notController"}`).

### C. Signal Strength (RSSI) Proximity Monitoring
- ESP32 monitors the Wi-Fi RSSI of connected clients every 3 seconds (`RSSI_CHECK_INTERVAL`).
- Configurable settings:
  - `RSSI_THRESHOLD`: `-75 dBm`
  - `RSSI_HYSTERESIS`: `5 dBm` (signal must drop below `-80 dBm` to trigger out-of-range)
  - `OUT_OF_RANGE_TIMEOUT`: `10,000 ms` (10 seconds continuous out-of-range before handover)
  - `MAX_CLIENTS`: `4`
- **Proximity Note**: RSSI is an approximate RF indicator influenced by obstacles and antenna orientation; it serves as a proximity safeguard rather than an exact meter-level measurement.

### D. Robot Safety & Emergency Stop
- When the active controller disconnects or moves out of range:
  - The ESP32 **immediately halts movement / closes mouth / centers eyes** (`resetServos()`).
  - Privilege is transferred to the next eligible waiting phone with the best signal.
  - A `controllerChanged` broadcast is sent to all connected phones.
  - If the original phone returns, it is placed into waiting mode and **does not** disrupt the current controller.

---

## 4. How to Flash the Updated ESP32 Firmware

### Required Libraries in Arduino IDE:
1. **WebSockets** by Markus Sattler (v2.4.1 or later)
2. **ArduinoJson** by Benoît Blanchon (v7.x or v6.x)
3. **ESP32Servo** by Kevin Harrington
4. Standard ESP32 core libraries (`WiFi`, `WebServer`, `DNSServer`, `ESPmDNS`, `Preferences`)

### Flashing Steps:
1. Open `esp32_firmware/esp32_firmware.ino` in Arduino IDE.
2. Select your ESP32 board (e.g., **ESP32 Dev Module**).
3. Connect your ESP32 via USB and select the appropriate COM port.
4. Click **Upload**.
5. Open Serial Monitor at **115200 baud** to see client registrations, RSSI tracking, and handover events.

---

## 5. How to Build the Android App (APK / AAB)

### Option A: Via GitHub Actions (Automated Cloud Build)
1. Push the code to GitHub (`main` branch).
2. Go to **Actions → Build Navis Android APK**.
3. Once completed, download the **Navis-Android-APK** artifact containing `app-debug.apk`.

### Option B: Local Android Build
```bash
# Navigate to the android directory
cd android

# Build Debug APK
./gradlew assembleDebug

# Output APK path:
# android/app/build/outputs/apk/debug/app-debug.apk

# Build Release APK / AAB (For Google Play Store)
./gradlew bundleRelease
```

---

## 6. How to Build the iOS App (Xcode / IPA)

### Prerequisites:
- macOS machine with Xcode 15+ and CocoaPods installed (`sudo gem install cocoapods`).

### Build Steps:
```bash
# 1. Install project dependencies
npm install

# 2. Sync web assets and plugins to iOS
npx cap sync ios

# 3. Open the iOS project in Xcode
npx cap open ios
# OR directly open:
# open ios/App/App.xcworkspace

# 4. In Xcode:
# - Select your Development Team under Signing & Capabilities.
# - Select generic iOS device or connected iPhone.
# - Choose Product → Archive.
# - In the Organizer window, click "Distribute App" to export an IPA (Ad-Hoc, Enterprise, or App Store).
```

### GitHub Actions iOS Build:
A workflow file has been created at `.github/workflows/build-ios.yml`. It runs automatically on push or via manual trigger on GitHub Actions using a macOS runner.

---

## 7. Multi-Device Handover Testing Procedure

1. **Connect Phone 1** to `Navis_Setup` or local Wi-Fi. Open the Navis app.
   - Status badge shows: **"🎮 Active Controller"** (Green).
   - Servos respond to voice and test buttons.
2. **Connect Phone 2** to the same network. Open the Navis app.
   - Status badge shows: **"⏳ Waiting for Control"** (Orange).
   - Dropdown displays `2/4 connected` with Phone 1 as Controller and Phone 2 as Waiting.
3. **Simulate Out of Range / Disconnect**:
   - Turn off Wi-Fi on Phone 1 or move away until RSSI drops below -75 dBm for 10 seconds.
   - Phone 2 displays toast: **"🎮 Control transferred successfully! You are now the active controller."**
   - Phone 2 indicator turns **Green**.
4. **Reconnect Phone 1**:
   - Turn Wi-Fi back on Phone 1.
   - Phone 1 reconnects and enters **Waiting Mode** without disrupting Phone 2.
