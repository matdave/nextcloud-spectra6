# Nextcloud Spectra 6 Photo Frame — Implementation Plan

## Goal and scope

Build a Docker service that retrieves images with a configured tag from Nextcloud and prepares a random image for a Good Display GDEP073E01 Spectra 6 display. A USB-powered ESP32-L(C73) frame checks in with the service every 15 minutes when it has saved Wi-Fi credentials. On failure, it keeps the image already on the display.

This document records the intended system and its constraints. The server, firmware, deployment, and handoff implementation is in this repository; live Nextcloud and physical hardware checks remain commissioning work.

## Hardware and constraints

- **Display:** Good Display GDEP073E01, a 7.3-inch, 800×480 Spectra 6 panel. Its native palette is black, white, red, yellow, green, and blue. It is reflective and bistable, so its image remains visible without power; it has no backlight.
- **Controller kit:** Good Display ESP32-L(C73), pairing an ESP32-L board with a DESPI-C73 display adapter. Confirm the exact board revision, pinout, example code, and supported driver against the kit in hand before hardware commissioning.
- **Power and refresh:** The frame is intended to remain USB-powered. A refresh can take tens of seconds, so plan for a responsive timeout and avoid unnecessary full refreshes. Verify actual refresh duration, waveform behavior, and panel-care requirements against the exact panel documentation and sample hardware; manufacturer listings do not provide a consistent basis for assuming a refresh time.
- **Connectivity:** The ESP32-L uses 2.4 GHz Wi-Fi. Setup instructions must say that a 2.4 GHz network is required; a 5 GHz-only network will not connect.
- **Wake behavior:** A setup button must wake the device when Wi-Fi has not been configured. Verify that the supplied board and button support wake from the selected sleep mode. If they do not, the design must add a wake-capable button or use an always-responsive USB-powered alternative.

## Recipient setup and normal use

Before handoff, preload each frame with the public HTTPS service URL and a unique device key. The recipient normally enters only their home Wi-Fi credentials; the Nextcloud credentials remain on the server.

Provide a short printed instruction card:

1. Connect the frame to USB power.
2. Press the setup button.
3. Join the Wi-Fi network named on the device label and enter the home Wi-Fi details in the setup page. Use a 2.4 GHz Wi-Fi network.
4. Wait for the frame to connect and display its first photo.

Some phones do not automatically open captive setup pages. The card must include the local fallback address to open in a browser while connected to the frame's setup network. The setup network should be uniquely protected and available only for a limited setup window; its SSID and password belong on the device label.

After setup, the frame checks the service every 15 minutes, updates the display only after receiving and validating a complete image, and sleeps between check-ins. If no Wi-Fi is saved, it sleeps until the setup button is pressed. Network, authentication, upstream, or image-processing failures must leave the current image unchanged. Reopening setup must not reveal a saved device key.

## Architecture and data flow

### On-demand photo service

Run a small Python HTTP service in a Docker container, using a lightweight web framework and Pillow. Each authenticated frame check-in triggers the work; do not require a scheduled background image cache for the initial implementation.

For each request, the service resolves the configured Nextcloud system-tag name, finds files carrying that tag which the configured Nextcloud account can access, and randomly chooses a supported image. Use a Nextcloud app password for authenticated WebDAV requests. Confirm the system-tag lookup and file-filter query against the exact deployed Nextcloud version before relying on them; the documented WebDAV `SEARCH` support alone does not establish that a given server can filter files by the required tag. If the query is unsupported, use a verified compatible lookup rather than silently returning unfiltered files.

Download and process candidates on demand. Correct EXIF orientation, fit within an 800×480 canvas without stretching, fill unused space with white, and dither to the six native panel colors. Bound response time, candidate count, file size, and decoded pixel count. Reject unsupported, malformed, or oversized files and try another candidate; return a clear service failure if none can be processed. Avoid retaining source images or generated frames longer than required to serve the request.

### Firmware configuration and setup

Use the ESP32 Arduino framework with PlatformIO as the initial firmware proposal. Persist Wi-Fi credentials, the HTTPS service URL, and the unique device key. The button opens a local setup portal that can replace these settings; it must never display a saved key, and a blank key field must not erase or disclose it. Validate new values and connectivity before replacing the working configuration so a typo does not strand the frame. Use a uniquely protected setup access point that closes after a limited setup window.

### Frame request and display update

The frame wakes on its 15-minute timer when Wi-Fi is configured, connects to Wi-Fi, obtains a valid clock for TLS certificate checks, and requests a frame over HTTPS. It validates the complete response before asking the display driver to update. Temporary network or server failures wait for the next scheduled check-in rather than causing a rapid retry loop. With no saved Wi-Fi, it sleeps until setup-button wake.

Investigate the Good Display exact-model ESP32 sample and the candidate `GxEPD2_730c_GDEP073E01` driver on the actual ESP32-L(C73) kit. The 192,000-byte image payload may not fit in available RAM alongside TLS and display buffers; test memory use and investigate flash-backed buffering or paged rendering rather than assuming a contiguous allocation will work.

### Frame endpoint contract

`GET /v1/frame` requires `Authorization: Bearer <device-key>` and returns one of:

| Response | Meaning | Frame behavior |
| --- | --- | --- |
| `200 OK` | A prepared frame is available. | Validate the format, dimensions, payload size, and every pixel index before refreshing. |
| `204 No Content` | No eligible tagged photo is available. | Keep the current image. |
| `401 Unauthorized` or `403 Forbidden` | The device key is invalid or revoked. | Keep the current image; require administrator action to restore access. |
| `503 Service Unavailable` | Nextcloud, lookup, download, or image processing failed temporarily. | Keep the current image and retry at the next scheduled check-in. |

The `200` response uses `application/vnd.spectra6.frame` and `X-Frame-Format: spectra6-4bpp-v1`. Its row-major payload is exactly 800×480 pixels at 4 bits per pixel: 192,000 bytes, with two pixels per byte and the first pixel in the high nibble. Define wire palette indices as 0 white, 1 black, 2 red, 3 yellow, 4 green, and 5 blue; values 6–15 are invalid. The firmware maps these wire values to the display driver's encoding. A failed or invalid response must never partially update the display.

### Interaction

```mermaid
graph LR
  Button --> Portal
  Portal --> Settings
  Settings --> Frame
  Frame -->|HTTPS check-in| Server
  Server -->|tag lookup and photo| Nextcloud
  Server -->|prepared pixels| Frame
  Frame --> Display
```

## Security and deployment

- Give each frame a unique, random, revocable bearer key. Keep the server-side device-key registry separate from the Nextcloud account; store only what is needed to validate keys and support rotation or revocation.
- Store the Nextcloud username and app password on the server, outside the image and version control, using an administrator-managed secret store or mounted secrets. Never place Nextcloud credentials on frames.
- Publish the frame endpoint through a public HTTPS reverse proxy. Define the proxy as the TLS termination boundary, restrict upstream access to the application, and retain certificate validation on both server-to-Nextcloud and frame-to-server connections.
- Validate the configured server URL as HTTPS. Do not follow redirects to another host when a request carries a device key or Nextcloud credentials. Synchronize device time before certificate validation; if validation fails, leave the display unchanged.
- Do not log bearer keys, app passwords, Wi-Fi credentials, or image contents. Avoid caching authenticated frame responses at the proxy. Rate-limit check-ins and apply request, download, decoding, and timeout limits.
- Protect the setup access point with a unique, time-limited password provided on the device label. Do not show a saved key in the portal. Validate new settings and connectivity before replacing working settings.
- Treat Wi-Fi credentials and device keys stored in device flash as exposed to physical-access risks. Assess available flash protection on the chosen board; provide key revocation and reprovisioning procedures rather than assuming the device is tamper-proof.

## Implementation status and remaining validation

1. **Photo service:** Implemented under `server/`, with focused tests and bounded Nextcloud WebDAV, image processing, authentication, and frame-payload handling. Verify the tag-filter `REPORT` behavior against the deployed Nextcloud version before relying on it.
2. **Deployment and handoff:** Implemented in `Dockerfile`, `compose.yaml`, and `README.md`; create and mount real secrets and configure the public HTTPS reverse proxy before deployment.
3. **Firmware:** Implemented under `firmware/` with configurable pin mappings, per-device provisioning, a protected setup portal, HTTPS polling, flash-backed validation, paged rendering, and sleep. Build and commission it on the actual ESP32-L(C73) kit.
4. **Physical validation:** Confirm the panel sample, exact pinout, six-color output, refresh timing, panel-care guidance, USB power, button wake, memory use, and portal behavior on representative phones. These checks require the actual panel, board, and phones.

## Validation checklist

- Confirm the tag lookup returns only files carrying the configured system tag and accessible to the service account on the deployed Nextcloud version. Check behavior when the tag is missing, no files match, or the account cannot access a candidate.
- Check that supported photos are EXIF-oriented, fitted without distortion on a white 800×480 canvas, and converted to the six-color wire palette. Verify malformed, unsupported, oversized, and excessive-dimension images are skipped safely.
- Verify endpoint behavior for valid, invalid, and revoked device keys; no eligible image; Nextcloud failures; and processing failures. Confirm all non-`200` responses preserve the existing display image.
- Verify a successful body is exactly 192,000 bytes for the documented 800×480 4-bit format, has the defined nibble order, and contains only palette indices 0–5. Reject truncated, oversized, wrong-version, or invalid-index responses before refresh.
- Test firmware provisioning and settings replacement, including 2.4 GHz Wi-Fi, setup-portal fallback URL, key non-disclosure, HTTPS certificate validation, periodic check-in, no-Wi-Fi button wake, and recovery at a later interval after connectivity returns.
- Test deployment with the public HTTPS proxy, server-side secrets, and per-device key revocation. Confirm logs contain no credentials or image contents.
- On the actual panel and kit, verify color mapping, image orientation, refresh duration, memory use, USB power, and button wake. On representative phones, verify captive-portal behavior and the printed fallback instructions; these checks require physical hardware and cannot be established by software tests alone.

## Risks and mitigations

- **Nextcloud compatibility:** System-tag filtering and tag visibility may vary by server version and account permissions. Verify the precise query against the deployed instance before implementation and keep the query behind a small adapter so a compatible lookup can be substituted.
- **Frame memory limits:** TLS, response buffering, and display-driver storage may exceed available RAM. Measure peak usage on the board and use bounded or flash-backed buffering if required.
- **Display behavior:** Actual refresh timing, color rendering, wake support, and panel-care needs are hardware-dependent. Validate with the exact panel and board before choosing sleep and refresh policies.
- **Setup friction:** Phones differ in captive-portal detection. Keep a printed local URL fallback, and confirm the setup network credentials are legible on the device label.
- **Credential exposure:** Device flash and physical access can expose Wi-Fi settings or a bearer key. Use unique revocable keys, assess available board protections, and make revocation and reprovisioning operationally straightforward.
- **Service latency and load:** On-demand lookup and image conversion happen at every check-in. Bound scans and request work, set timeouts, rate-limit devices, and measure performance with the expected number of frames and tagged files.

## References

- [Good Display GDEP073E01 product page](https://www.good-display.com/product/533.html)
- [GDEP073E01 panel specification, revision 1.0](https://www.laskakit.cz/user/related_files/gdep073e01-1-0.pdf)
- [Good Display ESP32-L(C73) kit and C73 adapter](https://www.good-display.com/product/338.html)
- [Good Display GDEP073E01 ESP32 sample](https://www.good-display.com/companyfile/1435.html)
- [GxEPD2 display driver library](https://github.com/ZinggJM/GxEPD2)
- [Nextcloud WebDAV operations](https://docs.nextcloud.com/server/stable/developer_manual/client_apis/WebDAV/basic.html) and [WebDAV search](https://docs.nextcloud.com/server/stable/developer_manual/client_apis/WebDAV/search.html)
- [Nextcloud system tags](https://docs.nextcloud.com/server/stable/user_manual/en/files/tagging.html)