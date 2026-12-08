# OTA (Over-The-Air) Firmware Updates

OTA is **opt-in**. It is enabled by adding `-D OTA_ENABLED` to `build_flags` in `platformio.ini`. Without this flag, zero OTA code is compiled — there is no runtime cost and no dependency on an external server.

## How it works

The device fetches a manifest over HTTPS with HTTP Basic Auth. The manifest has one entry per firmware (`stationary`, `rover`, `rover-cyd`) with `version`, `url` and `md5`. If the entry's `version` differs from the running `FW_VERSION`, the device downloads the new `.bin`, verifies its MD5, flashes it to the inactive OTA partition, and reboots.

When the device checks:

| Firmware | Manifest key | When |
|----------|--------------|------|
| `env:stationary` (base station) | `stationary` | Every `OTA_CHECK_INTERVAL_MS` (5 min); up to 3 retries per new md5 |
| `env:rover` (ESP32-S3) | `rover` | **Once per boot**, see below |
| `env:rover-cyd` (CYD) | `rover-cyd` | **Once per boot**, see below |

The key is matched with its quotes, so `"rover"` never matches `"rover-cyd"`.

**Rover (since 0.16.0):** one check per boot, only while the boot screen is up (the accuracy gate has not passed yet), once WiFi and the clock are ready. MQTT starts only after this check, so the CYD (no PSRAM) never holds the MQTT and OTA TLS sessions at the same time; the `[OTA] Heap at manifest check` line shows the headroom. On the CYD the boot screen shows `Update  <ver> is current`, or the download progress with `DO NOT POWER OFF`, or `[SKIP] <reason>` on any failure (server unreachable, HTTP error, bad MD5, flash/verify error). After a failure WiFi, NTRIP and MQTT are restored and nothing is retried until the next boot (a watchdog reboot counts). There is no periodic polling on the rover: the hotspot is only on while leveling, and the rover must never reboot under the operator. If the gate passes before WiFi + time are ready, the check is skipped for that boot.

The CYD uses `min_spiffs.csv` (two 0x1E0000 app slots) since 0.16.0; the stock `esp32dev` table has only 0x140000 per slot. The first 0.16.0 flash must be a USB `pio run -e rover-cyd -t upload` (it writes the new partition table; NVS at 0x9000 with the presets is untouched). Never `erase_flash`.

## Enabling OTA

Add `-D OTA_ENABLED` to `build_flags` in `platformio.ini`:

```ini
build_flags = -D MODE_STATIONARY -D OTA_ENABLED
```

Set your server URL in `src/config.h`:

```cpp
constexpr char     OTA_BASE_URL[]        = "https://iot.katatai.com";   // manifest "url"s are appended
#ifdef BENCH_BUILD
constexpr char     OTA_MANIFEST_URL[]    = "https://iot.katatai.com/ota/bench/manifest.json";
#else
constexpr char     OTA_MANIFEST_URL[]    = "https://iot.katatai.com/ota/manifest.json";
#endif
constexpr uint32_t OTA_CHECK_INTERVAL_MS = 300000UL;  // 5 minutes (stationary only)
```

The OTA server is `https://iot.katatai.com/ota` (the `ota` service of the katatai Swarm IoT stack, deployed from the `mqtt-monitoring` repo). Until 0.15.0 it was `https://rtk-ota.top/firmware/...`, which was decommissioned on 2026-12-07 after the base station updated to 0.15.1 through the new server.

| What | URL |
|------|-----|
| Production manifest | `https://iot.katatai.com/ota/manifest.json` |
| Production binaries | `https://iot.katatai.com/ota/stationary.bin`, `/ota/rover.bin`, `/ota/rover-cyd.bin` |
| Bench manifest (`env:stationary-bench`, `BENCH_BUILD`) | `https://iot.katatai.com/ota/bench/manifest.json` |
| Bench binary | `https://iot.katatai.com/ota/bench/stationary.bin` |

The content still lives in the `rtk-ota-server` repo under `firmware/` (with `/firmware/...` urls). The only way to release it to `iot.katatai.com` is `mqtt-monitoring/deploy/swarm/deploy.sh ota`: it takes the **committed** `firmware/` directory of `rtk-ota-server` (the whole directory, production manifest included), rewrites the manifest urls from `/firmware/` to `/ota/`, checks every url and md5, and rolls the `iot_ota` service.

Set your OTA credentials in `src/secrets.cpp`:

```cpp
const char* OTA_USER     = "otauser";
const char* OTA_PASSWORD = "your_ota_password";
```

## Disabling OTA

Remove `-D OTA_ENABLED` from `build_flags` (or just don't add it). The OTA source files still exist but compile to nothing.

## Versioning

`CHANGELOG.md` in the firmware repo is the single source of truth for the firmware version. The PlatformIO build script `read_version.py` extracts the latest version from the first `## [x.y.z]` heading (skipping `[Unreleased]`) and injects it as `-D FW_VERSION="x.y.z"` at compile time. This version appears in MQTT metrics as the `fw_version` label.

The OTA server's `build.sh` also reads from the same `CHANGELOG.md` to set the version in the manifest.

## Setting up your own OTA server

The OTA server is a simple static file server (nginx) running in Docker. It serves two firmware binaries and a JSON manifest behind HTTP Basic Auth. You can host it anywhere that runs containers — a VPS, a cloud run service, or any Docker-based PaaS.

### Directory structure

```
rtk-ota-server/
├── Dockerfile
├── .htpasswd
├── nginx.conf
├── build.sh
└── firmware/
    ├── manifest.json
    ├── stationary.bin
    ├── rover.bin
    └── rover-cyd.bin
```

### Dockerfile

```dockerfile
FROM nginx:alpine

COPY nginx.conf /etc/nginx/conf.d/default.conf
COPY .htpasswd /etc/nginx/.htpasswd
COPY firmware/ /usr/share/nginx/html/firmware/

EXPOSE 8080
```

### nginx.conf

```nginx
server {
    listen 8080;
    server_name _;

    root /usr/share/nginx/html;

    location /firmware/ {
        auth_basic "OTA";
        auth_basic_user_file /etc/nginx/.htpasswd;
        autoindex off;
        types {
            application/octet-stream bin;
            application/json        json;
        }
        default_type application/octet-stream;
    }

    location /healthz {
        return 200 'ok';
        add_header Content-Type text/plain;
    }

    location / {
        return 404;
    }
}
```

### .htpasswd

Generate with:
```bash
printf 'otauser:%s\n' "$(openssl passwd -apr1 'your_ota_password')"
```

### firmware/manifest.json

```json
{
  "stationary": {
    "version": "0.5.0",
    "url": "/firmware/stationary.bin",
    "md5": "520e0ea0e4ac5ac9a9bcf2ff31ea7d0e"
  },
  "rover": {
    "version": "0.5.0",
    "url": "/firmware/rover.bin",
    "md5": "4f2973d607766d5763b6f2976ed2ae67"
  },
  "rover-cyd": {
    "version": "0.16.0",
    "url": "/firmware/rover-cyd.bin",
    "md5": "0123456789abcdef0123456789abcdef"
  }
}
```

The `url` field is a path relative to the server root. The device prepends `OTA_BASE_URL` to form the full download URL (on `iot.katatai.com` the deploy rewrites `/firmware/` to `/ota/`). The device updates whenever the manifest `version` **differs** from its own `FW_VERSION` (an older version too); `md5` verifies the download.

### build.sh

The script below is the original two-firmware version. Since 0.16.0 it also needs a `rover-cyd` build (`pio run -e rover-cyd` → `firmware/rover-cyd.bin`) and a `rover-cyd` manifest entry; `deploy.sh ota` checks every manifest entry generically.

A helper script that builds the firmwares, copies the `.bin` files, computes MD5 checksums, and updates the manifest. It reads the version from `CHANGELOG.md` in the firmware repo. Place the OTA server repo as a sibling directory:

```bash
#!/usr/bin/env bash
set -euo pipefail

FIRMWARE_DIR="$(cd "$(dirname "$0")" && pwd)/firmware"
RTK_REPO="${1:-$(cd "$(dirname "$0")/../rtk-rover-and-station" && pwd)}"

if [ ! -f "$RTK_REPO/platformio.ini" ]; then
    echo "Error: Cannot find rtk-rover-and-station repo at $RTK_REPO"
    echo "Usage: $0 [path-to-rtk-rover-and-station]"
    exit 1
fi

# Read version from CHANGELOG.md (first versioned heading, skip [Unreleased])
VERSION=$(grep -oP '## \[\K[0-9]+\.[0-9]+\.[0-9]+' "$RTK_REPO/CHANGELOG.md" | head -1)
if [ -z "$VERSION" ]; then
    echo "Error: Could not extract version from CHANGELOG.md"
    exit 1
fi

echo "==> Version from CHANGELOG.md: $VERSION"

echo "==> Building stationary firmware..."
(cd "$RTK_REPO" && pio run -e stationary)
cp "$RTK_REPO/.pio/build/stationary/firmware.bin" "$FIRMWARE_DIR/stationary.bin"

echo "==> Building rover firmware..."
(cd "$RTK_REPO" && pio run -e rover)
cp "$RTK_REPO/.pio/build/rover/firmware.bin" "$FIRMWARE_DIR/rover.bin"

STATIONARY_MD5=$(md5sum "$FIRMWARE_DIR/stationary.bin" | cut -d' ' -f1)
ROVER_MD5=$(md5sum "$FIRMWARE_DIR/rover.bin" | cut -d' ' -f1)

echo "==> Updating manifest (version $VERSION)"

python3 -c "
import json
manifest = {
    'stationary': {
        'version': '$VERSION',
        'url': '/firmware/stationary.bin',
        'md5': '$STATIONARY_MD5'
    },
    'rover': {
        'version': '$VERSION',
        'url': '/firmware/rover.bin',
        'md5': '$ROVER_MD5'
    }
}
with open('$FIRMWARE_DIR/manifest.json', 'w') as f:
    json.dump(manifest, f, indent=2)
    f.write('\n')
"

echo "==> Done! version=$VERSION"
echo "    stationary.bin  md5=$STATIONARY_MD5"
echo "    rover.bin       md5=$ROVER_MD5"
echo "Next: commit and push to trigger deployment."
```

### Deployment workflow

1. Make firmware changes in `rtk-rover-and-station`
2. Update `CHANGELOG.md` with the new version and changes
3. Run `./build.sh` from the OTA server repo
4. Commit the updated `.bin` files and `manifest.json`
5. Release to `iot.katatai.com` with `mqtt-monitoring/deploy/swarm/deploy.sh ota` (needs `KATATAI_HOST`). Pushing `rtk-ota-server` `main` only keeps the repo in sync; it releases nothing
6. Within one check interval the base station fetches the new manifest, sees a different version, downloads, verifies the MD5, flashes, and reboots. Rovers update at their next boot with WiFi (the CYD: hotspot on at power-up)

### Testing locally

```bash
docker build -t rtk-ota-server .
docker run -p 8080:8080 rtk-ota-server

# Should return 401 (auth required)
curl -s -o /dev/null -w "%{http_code}" http://localhost:8080/firmware/manifest.json

# Should return 200
curl -u otauser:your_ota_password http://localhost:8080/firmware/manifest.json

# Health check (no auth)
curl http://localhost:8080/healthz
```
