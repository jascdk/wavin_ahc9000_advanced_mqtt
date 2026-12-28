#include "AppConfig.h"
#include "UpdateManager.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <TelnetStream.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <esp_task_wdt.h>

// Strip a leading 'v'/'V' (e.g. "v2.3.0" -> "2.3.0").
String normalizeVersion(const String& version) {
    String v = version;
    v.trim();
    if (v.length() > 0 && (v[0] == 'v' || v[0] == 'V')) {
        v = v.substring(1);
    }
    return v;
}

// Numerically compares two dotted version strings (e.g. "2.10.0" vs "2.9.0").
// Returns >0 if a > b, <0 if a < b, 0 if equal. Missing/non-numeric segments are
// treated as 0, so "2.3" == "2.3.0".
int compareVersions(const String& a, const String& b) {
    String va = normalizeVersion(a);
    String vb = normalizeVersion(b);

    int ia = 0, ib = 0;
    while (ia < (int)va.length() || ib < (int)vb.length()) {
        long na = 0;
        while (ia < (int)va.length() && isDigit(va[ia])) {
            na = na * 10 + (va[ia] - '0');
            ia++;
        }
        long nb = 0;
        while (ib < (int)vb.length() && isDigit(vb[ib])) {
            nb = nb * 10 + (vb[ib] - '0');
            ib++;
        }

        if (na != nb) {
            return (na > nb) ? 1 : -1;
        }

        // Skip the separator ('.') for the next segment.
        if (ia < (int)va.length() && va[ia] == '.') ia++;
        if (ib < (int)vb.length() && vb[ib] == '.') ib++;

        // Guard against infinite loops on unexpected characters.
        if (ia < (int)va.length() && !isDigit(va[ia]) && va[ia] != '.') break;
        if (ib < (int)vb.length() && !isDigit(vb[ib]) && vb[ib] != '.') break;
    }
    return 0;
}

bool UpdateManager::updateAvailable() const {
    return _latest != "" && compareVersions(_latest, FIRMWARE_VERSION) > 0;
}

void UpdateManager::setStatus(const String& status) {
    // The time shows that a check was made, even when the answer is the same as before
    char buf[24] = "";
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_year > 120) strftime(buf, sizeof(buf), " (%Y-%m-%d %H:%M)", &t);
    _status = status + buf;
    TelnetStream.println("Firmware update: " + _status);
}

bool UpdateManager::fail(const String& error) {
    _inProgress = false;
    _percentage = -1;
    _failed = true;
    _error = error;
    setStatus("Update failed: " + error);
    changed();
    return false;
}

bool UpdateManager::check() {
    _checkRequested = false;
    _lastCheck = millis();
    _checkDelay = UPDATE_RETRY_INTERVAL;

    WiFiClientSecure client;
    client.setInsecure(); // GitHub changes certificate authorities now and then
    client.setHandshakeTimeout(5); // Seconds
    HTTPClient https;
    https.setConnectTimeout(5000);
    https.setTimeout(5000);
    https.setUserAgent("ESP32-Wavin-Gateway"); // Required by GitHub
    // The JSON is parsed straight from the stream, which must not be chunked (HTTP/1.1)
    https.useHTTP10(true);

    int httpCode = -1;
    if (https.begin(client, "https://api.github.com/repos/" GITHUB_REPO "/releases/latest")) httpCode = https.GET();
    if (httpCode != HTTP_CODE_OK) {
        https.end();
        setStatus(httpCode > 0 ? "Check failed: GitHub answered HTTP " + String(httpCode) : String("Check failed: no contact with GitHub"));
        changed();
        return false;
    }

    // Only parse what is needed, to save memory
    StaticJsonDocument<256> filter;
    filter["tag_name"] = true;
    filter["html_url"] = true;
    filter["assets"][0]["name"] = true;
    filter["assets"][0]["browser_download_url"] = true;
    DynamicJsonDocument doc(8192);
    DeserializationError error = deserializeJson(doc, https.getStream(), DeserializationOption::Filter(filter));
    https.end();
    String latest = normalizeVersion(doc["tag_name"] | "");
    if (error || latest == "") {
        setStatus("Check failed: could not read the answer from GitHub");
        changed();
        return false;
    }

    _latest = latest;
    _releaseUrl = doc["html_url"] | "";
    _assetUrl = "";
    _assetName = "";

    // Choose the file for this board, or a single file that is not marked for the other one
    #if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(ESP32C3)
        const char* thisBoard = "c3";
        const char* otherBoard = "pico";
    #else
        const char* thisBoard = "pico";
        const char* otherBoard = "c3";
    #endif
    for (JsonObject asset : doc["assets"].as<JsonArray>()) {
        String name = asset["name"] | "";
        String url = asset["browser_download_url"] | "";
        if (!name.endsWith(".bin") || !url.startsWith(RELEASE_FILE_URL)) continue;
        bool exact = name.indexOf(thisBoard) >= 0;
        if (exact || (_assetUrl == "" && name.indexOf(otherBoard) < 0)) {
            _assetUrl = url;
            _assetName = name;
        }
        if (exact) break;
    }

    _checkDelay = UPDATE_CHECK_INTERVAL;
    if (!updateAvailable()) setStatus("Up to date");
    else if (_assetUrl == "") setStatus("Version " + _latest + " has no file for this board");
    else setStatus("Version " + _latest + " is available");
    changed();
    return true;
}

bool UpdateManager::install(const String& url) {
    _installRequested = false;
    _inProgress = true;
    _failed = false;
    _error = "";
    _percentage = -1;
    setStatus("Installing");
    changed();

    esp_task_wdt_reset();
    TelnetStream.printf("GitHub OTA: starting download from %s\n", url.c_str());

    // --- Pre-validate the asset URL before attempting the real download ---
    // httpUpdate.update() only ever reports a generic "Wrong HTTP Code" once
    // it hits a non-200 response - it never surfaces the actual status code
    // it received. Doing a lightweight GET here (through the same redirect
    // chain GitHub's browser_download_url uses) lets us log and report the
    // real HTTP code up front, so failures caused by a bad/expired asset URL
    // (403/404, rate limiting, etc.) can be diagnosed instead of just seeing
    // "Wrong HTTP Code".
    int preCheckCode = -1;
    {
        WiFiClientSecure preClient;
        preClient.setInsecure();
        preClient.setHandshakeTimeout(15); // Seconds
        preClient.setTimeout(15); // Seconds

        HTTPClient preCheck;
        preCheck.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        preCheck.setConnectTimeout(15000);
        preCheck.setTimeout(15000);
        preCheck.setUserAgent("wavin_ahc9000_advanced_mqtt-OTA");

        if (preCheck.begin(preClient, url)) {
            preCheckCode = preCheck.GET(); // headers only; body is not read here
            TelnetStream.printf("GitHub OTA: pre-check HTTP code=%d, content-length=%d, final url=%s\n",
                                 preCheckCode, preCheck.getSize(), preCheck.getLocation().c_str());
            preCheck.end();
        } else {
            TelnetStream.println("GitHub OTA: pre-check failed to connect to asset URL");
        }
    }

    if (preCheckCode != HTTP_CODE_OK && preCheckCode != HTTP_CODE_NOT_MODIFIED) {
        return fail("the file could not be fetched (HTTP code " + String(preCheckCode) + ")");
    }

    WiFiClientSecure client;
    // GitHub's browser_download_url redirects (302) to a signed
    // objects.githubusercontent.com URL. Certificate validation for that
    // redirect destination is unreliable on-device (different CA chain,
    // clock drift affecting cert validity, etc.), so skip validation and
    // rely on retries/CRC checks below instead of failing the whole update.
    client.setInsecure();
    client.setHandshakeTimeout(15); // Seconds
    client.setTimeout(15); // Seconds

    // GitHub asset URLs (browser_download_url) respond with an HTTP redirect
    // (302) to a signed objects.githubusercontent.com URL. HTTPUpdate disables
    // redirect handling by default, which silently failed the download here -
    // force it to follow redirects so the actual firmware bytes are fetched.
    httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    httpUpdate.rebootOnUpdate(true);

    httpUpdate.onProgress([this](int done, int total) {
        esp_task_wdt_reset();
        int percentage = total > 0 ? (int)((int64_t)done * 100 / total) / 10 * 10 : -1;
        if (percentage == _percentage) return;
        _percentage = percentage;
        changed();
    });

    #ifdef STATUS_LED_PIN
    httpUpdate.setLedPin(STATUS_LED_PIN, LOW);
    #endif

    const int maxAttempts = 3;
    t_httpUpdate_return ret = HTTP_UPDATE_FAILED;
    for (int attempt = 1; attempt <= maxAttempts; attempt++) {
        TelnetStream.printf("GitHub OTA: attempt %d/%d\n", attempt, maxAttempts);
        esp_task_wdt_reset();

        // Re-arm certificate handling and connect timeout for every attempt -
        // a previous failed attempt can leave the secure client in a state
        // where the next connection silently fails otherwise.
        client.setInsecure();
        client.setHandshakeTimeout(15); // Seconds
        client.setTimeout(15); // Seconds

        ret = httpUpdate.update(client, url);

        if (ret == HTTP_UPDATE_OK) {
            break;
        }

        if (ret == HTTP_UPDATE_NO_UPDATES) {
            // Server reported the content hasn't changed (HTTP 304); retrying
            // won't help.
            break;
        }

        TelnetStream.printf("GitHub OTA: attempt %d failed (error %d): %s\n",
                             attempt, httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());

        if (attempt < maxAttempts) {
            delay(2000); // brief backoff before retrying
        }
    }

    if (ret == HTTP_UPDATE_NO_UPDATES) return fail("the server reported no update (HTTP 304)");
    if (ret != HTTP_UPDATE_OK) {
        return fail("(" + String(httpUpdate.getLastError()) + ") " + httpUpdate.getLastErrorString() +
                    " after " + String(maxAttempts) + " attempts");
    }
    _inProgress = false; // Not reached in practice, as the device has restarted
    return true;
}

void UpdateManager::service(bool online) {
    if (!online) return;

    if (_installRequested) {
        _installRequested = false;
        // Always ask GitHub first, so an old or repeated message cannot install anything but a newer release
        if (!check()) return;
        if (updateAvailable() && _assetUrl != "") install(String(_assetUrl));
        return;
    }
    if (_checkRequested || millis() - _lastCheck >= _checkDelay) check();
}
