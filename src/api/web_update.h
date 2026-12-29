/*
 * SparkMiner - Firmware update over the network (GET/POST /update)
 *
 * Included by web_api.cpp only, after web_settings.h (shares its server
 * instance, login and page helpers).
 *
 * GPL v3 License
 */

#ifndef WEB_UPDATE_H
#define WEB_UPDATE_H

// Every build carries this string; an upload has to contain the same one, so
// firmware for a different board is refused before it can be booted.
static const char FW_BOARD_MARKER[] __attribute__((used)) = "SPARKMINER-FW-BOARD:" BOARD_NAME ";";
#define FW_MARKER_LEN           (sizeof(FW_BOARD_MARKER) - 1)

#define FW_CONFIRM_AFTER_MS     60000       // Uptime with WiFi until a new firmware counts as good
#define FW_APP_DESC_OFFSET      32          // esp_app_desc_t follows image + segment header
#define FW_APP_DESC_MAGIC       0xABCD5432

static bool s_updActive = false;            // Upload in progress, mining paused
static bool s_updOk = false;                // Image complete and accepted
static bool s_updMarkerFound = false;
static size_t s_updBytes = 0;
static char s_updError[96] = "";
static uint8_t s_updTail[FW_MARKER_LEN - 1];
static size_t s_updTailLen = 0;

// Keep a new firmware "pending" until updateTick() confirms it. If it crashes or
// never gets that far, the bootloader starts the previous one on the next boot.
extern "C" bool verifyRollbackLater() {
    return true;
}

static void updateTick() {
    static bool done = false;
    if (done || millis() < FW_CONFIRM_AFTER_MS || WiFi.status() != WL_CONNECTED) return;
    done = true;
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        web_api_log("UPDATE new firmware confirmed");
    }
}

static void updateFail(const char *msg) {
    if (!s_updError[0]) {
        strncpy(s_updError, msg, sizeof(s_updError) - 1);
        web_api_log("UPDATE failed: %.90s", s_updError);
    }
    if (Update.isRunning()) Update.abort();
    if (s_updActive) {
        s_updActive = false;
        miner_set_paused(false);
    }
}

// Search the marker in the stream, including matches that span two chunks
static void updateScanMarker(const uint8_t *data, size_t len) {
    if (s_updMarkerFound) return;
    uint8_t join[2 * (FW_MARKER_LEN - 1)];
    size_t head = len < FW_MARKER_LEN - 1 ? len : FW_MARKER_LEN - 1;
    memcpy(join, s_updTail, s_updTailLen);
    memcpy(join + s_updTailLen, data, head);
    size_t joinLen = s_updTailLen + head;
    if (memmem(join, joinLen, FW_BOARD_MARKER, FW_MARKER_LEN) ||
        memmem(data, len, FW_BOARD_MARKER, FW_MARKER_LEN)) {
        s_updMarkerFound = true;
        return;
    }
    if (len >= FW_MARKER_LEN - 1) {
        s_updTailLen = FW_MARKER_LEN - 1;
        memcpy(s_updTail, data + len - s_updTailLen, s_updTailLen);
    } else {
        size_t keep = joinLen < FW_MARKER_LEN - 1 ? joinLen : FW_MARKER_LEN - 1;
        memmove(s_updTail, join + joinLen - keep, keep);
        s_updTailLen = keep;
    }
}

static const char *updateCheckHeader(const uint8_t *d, size_t len) {
    uint32_t desc = 0;
    if (len >= FW_APP_DESC_OFFSET + 4) memcpy(&desc, d + FW_APP_DESC_OFFSET, 4);
    if (d[0] != ESP_IMAGE_HEADER_MAGIC || desc != FW_APP_DESC_MAGIC)
        return "Not an application image. Use the *_firmware.bin file, not *_factory.bin.";
    if ((d[12] | (d[13] << 8)) != CONFIG_IDF_FIRMWARE_CHIP_ID)
        return "This firmware is for a different ESP32 chip.";
    return NULL;
}

// Runs while the request body arrives, before handleUpdatePost()
static void handleUpdateUpload() {
    HTTPUpload &up = s_server->upload();

    if (up.status == UPLOAD_FILE_START) {
        s_updOk = false;
        s_updMarkerFound = false;
        s_updBytes = 0;
        s_updTailLen = 0;
        s_updError[0] = '\0';

        char pass[40];
        nvs_web_password_get(pass, sizeof(pass));
        if (!s_server->authenticate(WEB_SETTINGS_USER, pass) || !settingsSameOrigin()) {
            updateFail("Not authorized.");
            return;
        }
        if (!esp_ota_get_next_update_partition(NULL)) {
            updateFail("No second firmware slot in this flash layout. Install once over USB.");
            return;
        }
        s_updActive = true;
        miner_set_paused(true);
        web_api_log("UPDATE upload started, mining paused");
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) updateFail(Update.errorString());
        return;
    }

    if (up.status == UPLOAD_FILE_ABORTED) {
        updateFail("Upload interrupted.");
        return;
    }
    if (s_updError[0] || !s_updActive) return;     // Already failed: drain the rest

    if (up.status == UPLOAD_FILE_WRITE) {
        if (up.currentSize == 0) return;
        if (s_updBytes == 0) {
            const char *err = updateCheckHeader(up.buf, up.currentSize);
            if (err) { updateFail(err); return; }
        }
        updateScanMarker(up.buf, up.currentSize);
        if (Update.write(up.buf, up.currentSize) != up.currentSize) {
            updateFail(Update.errorString());
            return;
        }
        s_updBytes += up.currentSize;
        vTaskDelay(1);                              // Let the core 0 idle task feed the watchdog
    } else if (up.status == UPLOAD_FILE_END) {
        if (!s_updMarkerFound) {
            updateFail("This firmware is not for this board (" BOARD_NAME ") or has no update support.");
        } else if (!Update.end(true)) {
            updateFail(Update.errorString());
        } else {
            s_updOk = true;                         // Mining stays paused until the restart
            web_api_log("UPDATE %u bytes written, restarting", (unsigned)s_updBytes);
        }
    }
}

static void handleUpdatePost() {
    if (!settingsAuth()) return;
    if (!settingsSameOrigin()) {
        settingsMessage(403, "Rejected", "Cross-site request blocked.", false);
        return;
    }
    if (!s_updOk) {
        settingsMessage(400, "Update failed", s_updError[0] ? s_updError : "No firmware file received.", false);
        return;
    }
    s_updOk = false;
    settingsMessage(200, "Update installed",
        "The miner restarts with the new firmware; this page returns to the status view in 20 seconds.", true);
    s_restartAtMs = millis() + 1500;
}

static void handleUpdateGet() {
    if (!settingsAuth()) return;
    char pass[40];
    nvs_web_password_get(pass, sizeof(pass));

    String s;
    s.reserve(3200);
    s = SETTINGS_HEAD;
    s += "<h1>Firmware update</h1><p class='note'><a href='/'>&larr; Status</a> &middot; <a href='/settings'>Settings</a></p>"
         "<p>Installed: " AUTO_VERSION ", built " __DATE__ " " __TIME__ "<br>Board: " BOARD_NAME "</p>";
    if (strcmp(pass, AP_PASSWORD) == 0) {
        s += "<p class='err'>The default password is still set. Anyone on this network can install firmware. "
             "Change it on the settings page.</p>";
    }
    s += "<form id='f' method='POST' action='/update' enctype='multipart/form-data'>"
         "<label>Firmware file (*_firmware.bin)<input type='file' name='firmware' accept='.bin' required></label>"
         "<button id='b' type='submit'>Install update</button></form><p id='p' class='note'>"
         "Mining pauses during the update. Settings are kept. Do not switch the miner off.</p>"
         "<script>var f=document.getElementById('f'),b=document.getElementById('b'),p=document.getElementById('p');"
         "f.onsubmit=function(e){e.preventDefault();b.disabled=true;var x=new XMLHttpRequest();x.open('POST','/update');"
         "x.upload.onprogress=function(e){p.textContent='Uploading '+Math.round(e.loaded*100/e.total)+' %'};"
         "x.onload=function(){document.open();document.write(x.responseText);document.close();"
         "if(x.status==200)setTimeout(function(){location='/'},20000)};"
         "x.onerror=function(){p.textContent='Connection lost. Check the miner and try again.';b.disabled=false};"
         "x.send(new FormData(f))}</script></body></html>";
    s_server->sendHeader("Cache-Control", "no-store");
    s_server->send(200, "text/html", s);
}

#endif // WEB_UPDATE_H
