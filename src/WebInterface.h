#ifndef WEBINTERFACE_H
#define WEBINTERFACE_H

#include <WebServer.h>
#include <WavinController.h>
#include <PubSubClient.h>
#include "ConfigManager.h"

class WebInterface {
public:
    WebInterface(int port);
    void begin();
    void handleClient();

private:
    WebServer server;
    String restore_json_buffer;

    // Login and same-site check. Sends the refusal itself and returns false if not allowed.
    bool loginRequired();
    bool authorized();
    bool uploadAllowed();
    void route(const char* path, HTTPMethod method, void (WebInterface::*handler)());

    // Handlers
    void handleInfo();
    void handleSettings();
    void handleSaveSettings();
    void handleRoot();
    void handleReset();
    void handleReboot();
    void handleUpdate();
    void handleUpdateUpload();
    void handleGitHubCheck();
    void handleGitHubUpdate();
    void handleOtaStatus();
    void handleToggleTelnet();
    void handleToggleDarkMode();
    void handleDiscovery();
    void handleBackup();
    void handleRestore();
    void handleRestoreUpload();
};

#endif