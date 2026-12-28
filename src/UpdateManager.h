#ifndef UPDATEMANAGER_H
#define UPDATEMANAGER_H

#include <Arduino.h>
#include <functional>
#include "AppConfig.h"

// Finds and installs firmware from this project's GitHub releases.
// Used by both the web interface and the Home Assistant update entity.
class UpdateManager {
public:
    // Asks GitHub for the latest release. Blocks for a few seconds.
    bool check();
    // Downloads and installs a release file. The device restarts if it succeeds.
    bool install(const String& url);

    // Called from MQTT; the work is done in service(), outside the MQTT callback
    void requestCheck() { _checkRequested = true; }
    void requestInstall() { _installRequested = true; }
    // Runs requested work and the daily check
    void service(bool online);

    bool updateAvailable() const;
    bool inProgress() const { return _inProgress; }
    bool failed() const { return _failed; }
    const String& error() const { return _error; }
    const String& latestVersion() const { return _latest; }   // Empty until the first check
    const String& releaseUrl() const { return _releaseUrl; }
    const String& assetUrl() const { return _assetUrl; }      // Empty if there is no file for this board
    const String& assetName() const { return _assetName; }
    const String& status() const { return _status; }
    int percentage() const { return _percentage; }            // -1 when unknown

    // Called when something above has changed
    std::function<void()> onChange;

private:
    void setStatus(const String& status);
    bool fail(const String& error);
    void changed() { if (onChange) onChange(); }

    String _latest, _releaseUrl, _assetUrl, _assetName, _error;
    String _status = "Not checked yet";
    volatile bool _checkRequested = false;
    volatile bool _installRequested = false;
    bool _inProgress = false;
    bool _failed = false;
    int _percentage = -1;
    unsigned long _lastCheck = 0;
    unsigned long _checkDelay = UPDATE_FIRST_CHECK;
};

int compareVersions(const String& a, const String& b);

#endif
