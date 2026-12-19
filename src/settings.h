#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2025 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <functional>
#include <stdbool.h>
#include <string>

std::string getFPPDDir(const std::string& path = "");
std::string getFPPMediaDir(const std::string& path = "");

#define FPP_DIR getFPPDDir()
#define FPP_DIR_MEDIA(a) getFPPMediaDir(a)
#define FPP_DIR_CONFIG(a) getFPPMediaDir(std::string("/config") + a)
#define FPP_DIR_EFFECT(a) getFPPMediaDir(std::string("/effects") + a)
#define FPP_DIR_IMAGE(a) getFPPMediaDir(std::string("/images") + a)
#define FPP_DIR_MUSIC(a) getFPPMediaDir(std::string("/music") + a)
#define FPP_DIR_PLAYLIST(a) getFPPMediaDir(std::string("/playlists") + a)
#define FPP_DIR_PLUGIN(a) getFPPMediaDir(std::string("/plugins") + a)
#define FPP_DIR_SCRIPT(a) getFPPMediaDir(std::string("/scripts") + a)
#define FPP_DIR_SEQUENCE(a) getFPPMediaDir(std::string("/sequences") + a)
#define FPP_DIR_VIDEO(a) getFPPMediaDir(std::string("/videos") + a)
#define FPP_DIR_CRASHES(a) getFPPMediaDir(std::string("/crashes") + a)
#define FPP_FILE_LOG getFPPMediaDir("/logs/fppd.log")
#define FPP_FILE_SETTINGS getFPPMediaDir("/settings")

typedef enum fppMode {
    UNKNOWN_MODE = 0x00,
    BRIDGE_MODE = 0x01, // deprecated, not used by FPP 5.x+, but external controllers
                        // may report this mode
    PLAYER_MODE = 0x02,
    MASTER_MODE = 0x06, // deprecated, FPP <=4.x instance may report
                        // this mode
    REMOTE_MODE = 0x08
} FPPMode;

// Helpers
char* trimwhitespace(const char* str, int quotesAlso = 1);
char* modeToString(int mode);
const std::string getFPPmodeStr(FPPMode mode = UNKNOWN_MODE);

// Action functions
int LoadSettings(const char* base, bool logChanges = false);

// Setters & Getters
std::string getSetting(const char* setting, const char* defaultVal = "");
int getSettingInt(const char* setting, int defaultVal = 0);
int setSetting(const std::string& key, const std::string& value, bool persist = false);
int setSetting(const std::string& key, const int value);
int SetSetting(const std::string& key, const std::string& value);
int SetSetting(const std::string& key, const int value);

// The TCP port this player's web UI (Apache/PHP) listens on: the HTTPPort
// setting, which whatever installs the web server writes.  80 unless it is set
// to a valid port, which on a Pi or BeagleBone it never is.
int getHTTPPort();
// "http://127.0.0.1[:port]<path>": this player's own web UI, for fppd's calls
// into its PHP API.  Never hard-code http://localhost/ for those: a desktop
// install may serve the UI on another port.
std::string getLocalWebURL(const std::string& path);

// Returns true if MediaBackend is using the PipeWire/GStreamer stack
// (either Simple PipeWire or PipeWire Advanced — both share the same runtime).
bool isPipeWireBackend();

// listeners
void registerSettingsListener(const std::string& id, const std::string& setting, std::function<void(const std::string&)>&& cb);
// Waits for any call of that listener still running on another thread (so
// the caller may free what it captured), except when called from inside a
// listener. Don't call it holding a lock the listener takes.
void unregisterSettingsListener(const std::string& id, const std::string& setting);

FPPMode getFPPmode(void);
