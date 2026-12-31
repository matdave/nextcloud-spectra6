# Nextcloud Spectra 6 photo frame

This repository contains an on-demand photo service and ESP32 firmware for the Good Display GDEP073E01 / ESP32-L(C73) frame. The service authenticates each frame, discovers only files carrying the configured Nextcloud system tag, converts a random supported image, and returns the versioned 800×480 4-bit frame payload. Firmware stages and validates the whole response before refreshing the panel.

## Continuous integration and published image

GitHub Actions builds the Docker image on every push and pull request, and can also be started manually from the Actions tab. It publishes to `ghcr.io/matdave/nextcloud-spectra6` on pushes to the default branch and version-tag builds. Default-branch builds publish `latest`; all published builds also receive a commit-SHA tag, and version-tag builds retain their version tag. Pull requests and other branches are build-only.

Use the ready-to-configure [`docker-compose.example.yaml`](docker-compose.example.yaml) to deploy the published image. GHCR packages may be private initially: make the package public in its GitHub package settings for anonymous pulls, or authenticate with a token that has `read:packages` access before pulling. The local [`compose.yaml`](compose.yaml) remains available for building and running directly from source.

## Server deployment

Requirements: Docker Engine with the Compose plugin, a Nextcloud account with access to the photos and system tag, a Nextcloud app password, and a public HTTPS reverse proxy.

1. Copy `.env.example` to `.env` and set `NEXTCLOUD_URL` and the exact system-tag name. The URL must be HTTPS and must not contain credentials.
2. Create local secret files under `secrets/` (this directory is ignored by Git):
   - `nextcloud_username`: the service account's Nextcloud username.
   - `nextcloud_app_password`: an app password, not the account's normal password.
   - `device_key_hashes`: one lowercase SHA-256 digest per active device key, one per line.
3. Generate an independent URL-safe random bearer key for each frame (for example, `python -c 'import secrets; print(secrets.token_urlsafe(32))'`). Put the key on that frame during firmware provisioning; put only its lowercase SHA-256 digest in `device_key_hashes`. For rotation, add the new digest, provision the frame, then remove the old digest. Restart or recreate the service after changing the file; removing a digest revokes that key.
4. For the published image, run `docker compose -f docker-compose.example.yaml pull` followed by `docker compose -f docker-compose.example.yaml up -d`. To build and run from source instead, use `docker compose up --build -d`. Confirm `http://127.0.0.1:8000/healthz` returns `{"status":"ok"}` locally.
5. Configure the host's public HTTPS reverse proxy to forward only to `127.0.0.1:8000`. Preserve TLS validation at the frame and Nextcloud clients, do not cache `/v1/frame`, rate-limit repeated `/v1/frame` requests per device, do not log authorization headers or response bodies, and do not expose port 8000 publicly. The proxy is the public TLS termination boundary; restrict its upstream to this service.

The container reads mounted secret files and runs without root, a writable root filesystem, or Linux capabilities. Nextcloud's WebDAV `REPORT` tag filter has version- and configuration-dependent behavior. The service requests a tag-filtered report and independently checks the returned tag metadata; it never falls back to an unfiltered file listing. A failed or unsupported DAV query returns `503`, not an unfiltered photo.

`GET /v1/frame` accepts `Authorization: Bearer <device-key>`. A successful response is `application/vnd.spectra6.frame`, format `spectra6-4bpp-v1`, with exactly 192,000 bytes. Pixels are row-major, two per byte, first pixel in the high nibble; indices are white `0`, black `1`, red `2`, yellow `3`, green `4`, blue `5`. `204` means no eligible photo; `401` means an invalid or revoked key; `503` means a temporary upstream or processing failure. All non-`200` responses leave the display unchanged.

### Image processing

`IMAGE_PROCESSING` selects how photos are converted to the six inks:

- `auto` (default) measures each image, classifies it (photo, low- or high-contrast photo, illustration, text, line art, or pixel art), and picks the tone curve, lightness range, color matching, and dithering to suit. It dithers against the colors a Spectra 6 panel really shows (`PANEL_PALETTE` in `server/imaging.py`) rather than pure red, green, and so on. The chosen settings are written to the server log.
- `classic` applies one fixed contrast, saturation, and brightness boost to every image, then Sierra dithering against pure colors.

The heuristics and panel colors come from [epdoptimize](https://github.com/paperlesspaper/epdoptimize) (see `server/THIRD_PARTY_NOTICES.md`). Panels vary, so compare both modes on the actual frame. `auto` needs the compiled C library, which the Docker image includes; without it the server logs a warning and uses `classic`.

The server bounds WebDAV response sizes, image download sizes, decoded pixel count, candidate count, and request timeouts. It rejects redirects, malformed images, unsafe resource URLs, and responses lacking tag metadata. No live Nextcloud instance was available during implementation, so verify the `REPORT` behavior with the deployed Nextcloud version before handing out frames.

## Firmware build and provisioning

The PlatformIO project is under `firmware/`. It uses the ESP32 Arduino framework, LittleFS for bounded staging, Preferences for settings, and `GxEPD2_730c_GDEP073E01` in paged mode.

1. Install PlatformIO and confirm the exact ESP32-L(C73) board revision and flash size.
2. Copy `firmware/include/secrets.h.example` to `firmware/include/secrets.h`. Set the public HTTPS service URL, a unique frame key matching an active server digest, and a unique setup SSID and password. Never commit `secrets.h`.
3. Verify and set `EPD_CS_PIN`, `EPD_DC_PIN`, `EPD_RST_PIN`, `EPD_BUSY_PIN`, SPI pins, and `SETUP_BUTTON_PIN` in `firmware/include/board_config.h` for the board in hand. The checked-in defaults are generic ESP32 pins, not confirmed C73 wiring. The setup button must be active-low and connected to a GPIO that supports ESP32 deep-sleep external wake; if the supplied button cannot wake the selected sleep mode, wire an RTC-capable wake button or use an always-responsive USB-powered design.
4. Build and flash with `pio run -d firmware -e esp32l_c73 -t upload`.

The setup portal never renders a saved device key. A blank key field keeps the existing key; a blank Wi-Fi password keeps the existing password only when the SSID is unchanged, and otherwise selects an open network. The portal tests the proposed Wi-Fi connection and HTTPS endpoint before writing new settings, and stages the complete frame in LittleFS before validating each palette index and refreshing. Identical frames are skipped to avoid unnecessary full refreshes. ESP32 flash storage is not treated as tamper-proof; revoke keys server-side if a frame is lost.

The firmware uses HTTPS CA validation and requires working system time for certificate checks. TLS failures, authentication failures, malformed responses, unsupported payloads, and incomplete transfers do not trigger a display refresh. Timer check-ins occur every 15 minutes; with no saved Wi-Fi, the frame sleeps until the setup button wakes it. The ESP32 connects only to 2.4 GHz Wi-Fi.

## Recipient instruction card

1. Connect the frame to USB power.
2. Press the setup button.
3. Join the Wi-Fi network and enter the password printed on the frame label.
4. Enter home Wi-Fi details for a **2.4 GHz** network.
5. If the setup page does not open automatically, while connected to the frame's network open `http://192.168.4.1` in a browser.
6. Wait for the first photo. The screen remains visible when unplugged.

The setup network and password must be unique to each frame and printed clearly on its label. Captive-portal prompts differ by phone; the local URL above is the fallback.

## Checks and commissioning

Run the server tests with `python -m pip install -r server/requirements.txt pytest` followed by `PYTHONPATH=. pytest -q`.

Before delivery, test the actual Nextcloud tag query and permissions, authentication and revocation, every endpoint failure status, TLS through the public proxy, and the setup fallback on representative phones. On the exact panel and kit, verify the pinout, full six-color mapping, image orientation, refresh timing, memory use, USB power, and button wake. These hardware checks cannot be established by the host tests alone.