# DrainageGuard — Underground Drainage Monitoring and Cleaning

This project contains:

- A Firebase-connected website dashboard (`website/`).
- ESP32 firmware for four sensors and two motor actuators (`esp32/DrainageController/`).
- Realtime Database security rules (`firebase/database.rules.json`).

**This package does not create a Firebase project in your Google account.** Create the project in Firebase Console and paste its app/database settings into the provided configuration files.

## Behaviour requested

Blockage detection **does not use the YF-S201 flow reading**. A blockage event is triggered when BOTH float switches are active continuously for 5 seconds:

- Lower float active (GPIO 27)
- Upper float active / high-water (GPIO 26)

The YF-S201 is still measured and displayed on the website; it is telemetry only and is not part of the blockage rule.

After a trigger, the ESP32:

1. Moves the MG995 to the cleaning position.
2. Runs the BO motor for the configured duration.
3. Stops the BO motor and returns the servo home.
4. Waits for the water level to respond. Success is judged by the upper float becoming inactive (normal), not by flow rate.
5. If the upper float remains active, it retries once.
6. If the upper float is still active after the second attempt, it stops the motor and writes a `manualCleaningRequired` alert to Firebase. The website displays this alert. No SMS is sent.

Automatic mode defaults to OFF for safe commissioning. Turn it ON from the website only after confirming the actual float orientation, servo travel, brush clearance and emergency power cutoff. This setting is stored in ESP32 Preferences and persists across restarts.

## Part A — Create Firebase project

1. Open https://console.firebase.google.com/ and create a new Firebase project (or choose the project you intend to use for this drainage system).
2. In **Project settings → General → Your apps**, add a **Web app**. Register it and copy the Firebase web configuration.
3. Open **Build → Authentication → Get started → Sign-in method**. Enable **Email/Password**.
4. In **Authentication → Users**, create one operator email/password account. Use this same account in the website and in `secrets.h` for the ESP32.
5. Open **Build → Realtime Database → Create Database**. Choose the database location and create it.
6. Copy the exact Realtime Database URL shown in the database page. It may end in `firebaseio.com` or `firebasedatabase.app` depending on the location.
7. In Realtime Database → **Rules**, paste the contents of `firebase/database.rules.json` and publish.

The included rules allow reads/writes only to authenticated users, but currently any authenticated account in this Firebase project can access the prototype data. For deployment, tighten the rules to a dedicated owner UID/device path and consider separate command permissions. Do not use public read/write rules.

## Part B — Configure the website

1. Open `website/firebase-config.js`.
2. Replace the placeholders with the values from **Project settings → General → Your apps**. Include the `databaseURL` copied from Realtime Database.
3. Serve the `website` folder over HTTP. Do not open `index.html` directly as a `file://` page because browser modules and Firebase require an HTTP origin.
   - In VS Code, open the `website` folder and use the Live Server extension; or
   - With Python installed, open a terminal in `website` and run `python -m http.server 5500`.
4. Open `http://localhost:5500` (or the Live Server address) in Chrome.
5. Sign in with the operator account created in Firebase Authentication.

The dashboard shows:

- Lower and upper float status
- Rain status
- Flow rate and accumulated volume
- Blockage/cleaning status
- ESP32 online/offline state
- Manual servo, brush and cleaning-cycle commands
- Automatic-mode control
- Manual-cleaning-required alert and acknowledgement

## Part C — Configure ESP32

### Required Arduino IDE libraries

Install these from Library Manager:

- **ESP32Servo**
- **ArduinoJson** (version 6 or 7)

Use an ESP32 Arduino core with `WiFi`, `HTTPClient`, `WiFiClientSecure` and `Preferences` available (these are included with the ESP32 board package).

### Secrets file

1. In `esp32/DrainageController/`, copy `secrets.example.h` and name the copy `secrets.h`.
2. Fill in Wi-Fi SSID/password, Firebase Web API key, Realtime Database URL, and the operator email/password.
3. Keep `secrets.h` private. Do not upload it to a public repository or send it to anyone.
4. Open `DrainageController.ino` in Arduino IDE, select your ESP32 board and COM port, then upload.
5. After commissioning, the ESP32 can run from its regulated external supply without the USB cable. USB is only needed for programming or serial debugging.

### Firebase authentication used by ESP32

The ESP32 signs in to Firebase Authentication using the Email/Password REST endpoint and uses the returned Firebase ID token for authenticated Realtime Database REST requests. The token is refreshed by signing in again periodically. This follows Firebase's documented authenticated REST approach: https://firebase.google.com/docs/database/rest/auth and https://firebase.google.com/docs/reference/rest/auth.

The firmware uses `WiFiClientSecure::setInsecure()` as a prototype convenience, so HTTPS certificate validation is disabled. This is not recommended for a production or publicly deployed device. For deployment, configure certificate validation with the appropriate trusted CA certificate and tighten database rules.

## GPIO assignments

| Component | ESP32 GPIO |
|---|---:|
| Lower float | 27 |
| Upper float | 26 |
| Rain module DO | 25 |
| YF-S201 pulse | 32 |
| MG995 signal | 18 |
| L298N IN1 | 19 |
| L298N IN2 | 23 |

Float switches are configured as active LOW with `INPUT_PULLUP`. If the physical switch orientation produces the opposite logic, adjust `FLOAT_ACTIVE_LOW` in the firmware. Rain module digital output is configurable with `RAIN_ACTIVE_LOW`.

## Power and hardware safety

- Do not power the MG995 from the ESP32 USB/3V3 pin. Use its dedicated regulated supply within the servo's rated range and with adequate peak current.
- Keep the BO motor on its motor supply through the L298N. Confirm the L298N board's `5V-EN` jumper and logic-supply arrangement for the exact module.
- All low-voltage DC grounds must be common: ESP32 GND, servo supply OUT−, motor-supply OUT−, L298N GND and sensor grounds.
- Do not connect a 6V servo positive rail to the ESP32 5V or 3V3 pin.
- Verify every converter output with a multimeter before connecting loads.
- Keep the rotating brush clear during first tests. Provide a physical power cutoff; the software STOP command cannot remove mechanical load or guarantee a servo releases a jam.
- The YF-S201 wiring shown assumes an open-collector output and an external 10kΩ pull-up to ESP32 3V3. Some YF-S201 variants may use a different output stage. Verify the signal is safe for the ESP32 GPIO (never exceed the ESP32 input limit) before leaving it connected.
- The user's current YF-S201 calibration value (377.2 pulses/L) is provisional. Total volume resets on ESP32 power loss in this prototype.

## Realtime Database tree

The website and firmware use this path:

```text
drainage/
  device1/
    telemetry/
      lowerFloatActive
      upperFloatActive
      rainDetected
      flowRateLpm
      totalWaterLitres
      totalPulses
      automaticMode
      blockageDetected
      cleaningStatus
      cleaningAttempts
      servoStatus
      boMotorRunning
      manualCleaningRequired
      lastUpdated
    commands/
      latest/
        commandId
        action
        status
        requestedAt
        enabled (for SET_AUTO)
    alerts/
      manualCleaningRequired/
        required
        message
        attempts
        status
        createdAt
    system/
      online
```

Commands supported by the firmware:

- `SET_AUTO` with `enabled: true/false`
- `SERVO_TEST`
- `BRUSH_TEST`
- `CLEAN_NOW`
- `STOP`
- `ACK_MANUAL_CLEANED`

## Blockage detection and manual alert details

- Trigger: BOTH float inputs active continuously for 5 seconds. Flow rate is not checked by the blockage detector.
- Cleaning success: after a cleaning cycle and settling delay, upper float is no longer active.
- Retry: one additional cleaning cycle if the upper float remains active.
- Failure: after two unsuccessful cycles, motors stop, servo returns home and Firebase alert becomes `required: true`.
- Manual acknowledgement: the website sends `ACK_MANUAL_CLEANED`. Firmware only clears the alert when the upper float is no longer active.
- No SMS integration is included.

This is a prototype rule, not a guaranteed diagnosis of a blockage. Both floats being active can also result from a real high-water event. Test with a safe water setup and supervised manual override before unattended use.
