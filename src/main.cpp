#include <Arduino.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <prayer_bot_config.h>
#include "core/types.h"
#include "core/shared_state.h"

// Device and audio services
#include "managers/audio/azan_manager.h"
#include "managers/device/button_handler.h"
#include "managers/device/compass_manager.h"
#include "managers/device/display_manager.h"
#include "managers/device/shake_detector.h"
#include "managers/audio/voice_manager.h"

// Feature services
#include "managers/prayer/calendar_manager.h"
#include "managers/prayer/prayer_manager.h"
#include "managers/productivity/pomodoro_manager.h"
#include "managers/productivity/pomodoro_stats.h"

// Platform and application services
#include "managers/diagnostics/logger.h"
#include "managers/network/weather_manager.h"
#include "managers/network/wifi_manager.h"
#include "managers/storage/cache_manager.h"
#include "managers/storage/storage_manager.h"
#include "managers/ui/screen_router.h"
#include "managers/web/web_server_manager.h"

// Screen-specific behavior
#include "screens/dhikr_screen.h"

// ============================================================
//  PRAYER-BOT MAIN
//  Application entry point. Initializes all modules and runs
//  the main loop via FreeRTOS tasks.
// ============================================================

// --- Global shared state ---
Settings        g_settings;
SemaphoreHandle_t g_settingsMutex = nullptr;
SemaphoreHandle_t g_pomodoroMutex = nullptr;
SemaphoreHandle_t g_prayerDataMutex = nullptr;
SemaphoreHandle_t g_calendarMutex = nullptr;
WeatherData     g_weather;
DailyPrayers    g_todayPrayers;
NextPrayerInfo  g_nextPrayer;
ProhibitedTimes g_prohibited;
HijriDate       g_hijriDate;
PomodoroState   g_pomodoro;
IslamicEvent    g_todayEvent;

SystemScreen    g_currentScreen = SYS_SCREEN_PRAYER_FOCUS;
unsigned long   g_screenStartMs = 0;
volatile AzanState g_azanState  = AZAN_IDLE;
volatile bool   g_azanStopRequested = false;
volatile bool   g_webAzanStartRequested = false;
volatile bool   g_locationRefreshRequested = false;
volatile bool   g_prayerRefreshing = false;
volatile bool   g_weatherRefreshRequested = false;
volatile bool   g_weatherRefreshing = false;
volatile bool   g_ntpSyncRequested = false;
volatile bool   g_backgroundNetworkBusy = false;
volatile int8_t g_webScreenRequest = -1;
volatile uint8_t g_webPomodoroRequest = 0;
volatile uint8_t g_webDhikrRequest = 0;
volatile int16_t g_webVolumeRequest = -1;
VoiceState      g_voiceState    = VOICE_IDLE;

bool            g_wifiConnected  = false;
bool            g_timesynced     = false;
bool            g_weatherReady   = false;
bool            g_prayerReady    = false;

// --- FreeRTOS task handles ---
TaskHandle_t taskDisplayHandle   = NULL;
TaskHandle_t taskSchedulerHandle = NULL;
TaskHandle_t taskAudioHandle     = NULL;
TaskHandle_t taskNetworkHandle   = NULL;
TaskHandle_t taskWebServerHandle = NULL;
TaskHandle_t taskVoiceHandle     = NULL;

// --- Task functions ---
void taskDisplay(void* param);
void taskScheduler(void* param);
void taskNetwork(void* param);
void taskAudio(void* param);
void taskVoice(void* param);

namespace {
    bool dashboardRestartPending = false;
    unsigned long dashboardRestartAttemptMs = 0;

    bool publishPrayerData(const Settings& settings) {
        DailyPrayers prayers;
        NextPrayerInfo nextPrayer;
        ProhibitedTimes prohibited;
        PrayerManager::getTodayPrayers(prayers);
        PrayerManager::updateNextPrayer(nextPrayer, prohibited, settings);
        if (!lockPrayerData(portMAX_DELAY)) return false;
        g_todayPrayers = prayers;
        g_nextPrayer = nextPrayer;
        g_prohibited = prohibited;
        unlockPrayerData();
        return true;
    }

    bool publishNextPrayerData(const Settings& settings) {
        NextPrayerInfo nextPrayer;
        ProhibitedTimes prohibited;
        PrayerManager::updateNextPrayer(nextPrayer, prohibited, settings);
        if (!lockPrayerData(portMAX_DELAY)) return false;
        g_nextPrayer = nextPrayer;
        g_prohibited = prohibited;
        unlockPrayerData();
        return true;
    }

    void setPrayerReady(bool ready) {
        if (!lockPrayerData(portMAX_DELAY)) return;
        g_prayerReady = ready;
        unlockPrayerData();
    }

    bool publishCalendarData() {
        HijriDate hijriDate;
        IslamicEvent todayEvent;
        CalendarManager::getHijriDate(hijriDate);
        CalendarManager::getTodayEvent(hijriDate, todayEvent);
        if (!lockCalendarData(portMAX_DELAY)) return false;
        g_hijriDate = hijriDate;
        g_todayEvent = todayEvent;
        unlockCalendarData();
        return true;
    }

    void changeScreen(SystemScreen screen, bool touchTriggered = false) {
        if (screen == g_currentScreen) return;
        const bool leavingQuran = g_currentScreen == SYS_SCREEN_QURAN;
        const bool enteringQuran = screen == SYS_SCREEN_QURAN;
        if (leavingQuran) {
            VoiceManager::leaveSurahScreen();
            if (!WebServerManager::isRunning()) {
                dashboardRestartPending = true;
                dashboardRestartAttemptMs = 0;
            }
        }
        if (enteringQuran) {
            dashboardRestartPending = false;
            dashboardRestartAttemptMs = 0;
            WebServerManager::stop();
        }
        if (!touchTriggered) AzanManager::playScreenChangeBeep();
        g_currentScreen = screen;
        g_screenStartMs = millis();
        if (enteringQuran) VoiceManager::enterSurahScreen(3000UL);
        if (screen == SYS_SCREEN_WEATHER && g_wifiConnected)
            g_weatherRefreshRequested = true;
        if (screen == SYS_SCREEN_PRAYER_FOCUS && g_wifiConnected)
            g_locationRefreshRequested = true;
        ScreenRouter::draw(g_currentScreen);
    }

    void resumePomodoroAfterAzan() {
        if (!lockPomodoroState()) return;
        if (g_pomodoro.pausedByAzan) {
            PomodoroManager::resumeFromAzan(g_pomodoro);
        }
        unlockPomodoroState();
    }
}

// ============================================================
//  SETUP
// ============================================================

void setup() {
    Serial.begin(115200);
    delay(300);

    Serial.println();
    Serial.println("========================================");
    Serial.println("   PRAYER-BOT");
    Serial.println("   Mumins Personal Assistant");
    Serial.println("========================================");

    // 1. Initialize storage and load settings
    Logger::init(LOG_DEBUG);
    const bool storageReady = StorageManager::init();
    CacheManager::init();
    const bool settingsLoaded = StorageManager::loadSettings(g_settings);
    PomodoroStats::init();
    g_settingsMutex = xSemaphoreCreateMutex();
    if (!g_settingsMutex) {
        Logger::error("MAIN", "Could not create settings lock; dashboard settings will be read-only.");
    }
    g_pomodoroMutex = xSemaphoreCreateMutex();
    g_prayerDataMutex = xSemaphoreCreateMutex();
    g_calendarMutex = xSemaphoreCreateMutex();
    if (!g_pomodoroMutex || !g_prayerDataMutex || !g_calendarMutex) {
        Logger::error("MAIN", "Could not create shared-state locks.");
    }
    if (!storageReady) {
        Logger::error("STORAGE", "Persistent storage unavailable; settings cannot be saved.");
    } else if (!settingsLoaded) {
        Logger::warn("STORAGE", "Settings unavailable or invalid; safe defaults are active.");
    } else {
        Logger::info("MAIN", "Settings loaded.");
    }

    // 2. Initialize display
    if (DisplayManager::init()) {
        Serial.println("[MAIN] Display initialized.");
        DisplayManager::showStartupScreen();
    } else {
        Serial.println("[MAIN] Display init failed!");
    }

    // 3. Initialize buttons
    ButtonHandler::init();
    Serial.println("[MAIN] Buttons initialized.");

    // 4. Initialize shake detector
    ShakeDetector::init();
    Serial.println("[MAIN] Shake detector initialized.");
    CompassManager::init();

    // 5. Initialize Pomodoro with saved settings
    PomodoroManager::init(g_settings);
    if (lockPomodoroState()) {
        PomodoroManager::updateSettings(g_pomodoro, g_settings);
        g_pomodoro.currentCycle = 0;
        g_pomodoro.phase = POMODORO_IDLE;
        g_pomodoro.savedPhase = POMODORO_IDLE;
        g_pomodoro.pendingBreakPhase = POMODORO_SHORT_BREAK;
        unlockPomodoroState();
    }
    Serial.println("[MAIN] Pomodoro initialized.");

    // Audio is available even while the device is in Wi-Fi setup AP mode.
    if (AzanManager::init()) {
        AzanManager::setVolume(g_settings.volume);
    }

    // 6. Initialize prayer & calendar base data unconditionally (cached / Dhaka defaults)
    setPrayerReady(PrayerManager::init(g_settings));
    publishPrayerData(g_settings);
    CalendarManager::init(g_settings);
    publishCalendarData();
    Serial.println("[MAIN] Prayer data and calendar initialized.");

    // 7. Connect WiFi (or start AP for setup)
    DisplayManager::showConnectingScreen();
    g_wifiConnected = WifiManager::init(g_settings);

    if (g_wifiConnected) {
        Serial.println("[MAIN] WiFi connected.");

        // Sync time via NTP
        g_timesynced = WifiManager::syncNTP(g_settings);

        // Fetch live prayer data
        if (PrayerManager::refresh(g_settings)) {
            publishPrayerData(g_settings);
            publishCalendarData();
            Serial.println("[MAIN] Live prayer data fetched.");
        }

        // Fetch weather
        g_weatherReady = WeatherManager::update(g_settings, g_weather);
        if (g_weatherReady) {
            Serial.println("[MAIN] Weather data ready.");
        }

        // Start web server
        if (WebServerManager::init(g_settings))
            Serial.println("[MAIN] Web server started.");
    } else {
        Serial.println("[MAIN] WiFi not connected. Starting AP mode...");
        if (!WifiManager::isAPMode()) {
            WifiManager::startAP();
        }
        if (!WebServerManager::init(g_settings))
            Logger::error("WEB", "Dashboard server could not be started.");
    }

    // 14. Draw initial screen
    g_screenStartMs = millis();
    ScreenRouter::draw(g_currentScreen);

    // 15. Create FreeRTOS tasks
    if (xTaskCreatePinnedToCore(taskDisplay, "Display", 8192, NULL, 2,
                                &taskDisplayHandle, 1) != pdPASS) {
        Logger::error("MAIN", "Could not start the display task.");
    }
    if (xTaskCreatePinnedToCore(taskScheduler, "Scheduler", 8192, NULL, 3,
                                &taskSchedulerHandle, 0) != pdPASS) {
        Logger::error("MAIN", "Could not start the scheduler task.");
    }
    if (xTaskCreatePinnedToCore(taskNetwork, "Network", 16384, NULL, 1,
                                &taskNetworkHandle, 0) != pdPASS) {
        Logger::error("MAIN", "Could not start the network task.");
    }
    if (xTaskCreatePinnedToCore(taskAudio, "Audio", 8192, NULL, 4,
                                &taskAudioHandle, 1) != pdPASS) {
        Logger::error("MAIN", "Could not start the audio task.");
    }
    if (xTaskCreatePinnedToCore(taskVoice, "Voice", 16384, NULL, 1,
                                &taskVoiceHandle, 0) != pdPASS) {
        Logger::error("MAIN", "Could not start the voice task.");
    }

    Serial.println("[MAIN] All tasks started. Prayer-Bot ready.");
    Serial.println("========================================");
}

// ============================================================
//  LOOP (unused - work is done in FreeRTOS tasks)
// ============================================================

void loop() {
    WifiManager::processCaptivePortal();
    vTaskDelay(pdMS_TO_TICKS(10));
}

// ============================================================
//  TASK: Display & UI
//  Handles screen updates, button input, and screen cycling.
// ============================================================

void taskDisplay(void* param) {
    TickType_t lastWake = xTaskGetTickCount();
    unsigned long lastScreenUpdateMs = millis();

    for (;;) {
        // Service OLED health
        DisplayManager::service();

        // Handle button presses
        ButtonHandler::update();
        WebServerManager::processDashboardControl();
        const unsigned long now = millis();
        if (dashboardRestartPending && !VoiceManager::isCloudRequestBusy() &&
            !g_backgroundNetworkBusy &&
            (dashboardRestartAttemptMs == 0 ||
             now - dashboardRestartAttemptMs >= 5000UL)) {
            dashboardRestartAttemptMs = now;
            if (WebServerManager::init(g_settings)) {
                dashboardRestartPending = false;
                dashboardRestartAttemptMs = 0;
            }
        }
        int8_t webScreenRequest = g_webScreenRequest;
        g_webScreenRequest = -1;
        if (webScreenRequest >= 0 && webScreenRequest < SYS_SCREEN_COUNT) {
            changeScreen((SystemScreen)webScreenRequest);
        }

        uint8_t webPomodoroRequest = g_webPomodoroRequest;
        g_webPomodoroRequest = 0;
        if (webPomodoroRequest == 1 && g_azanState != AZAN_PLAYING) {
            if (lockPomodoroState()) {
                PomodoroManager::togglePause(g_pomodoro);
                unlockPomodoroState();
            }
        } else if (webPomodoroRequest == 2) {
            if (lockPomodoroState()) {
                PomodoroManager::reset(g_pomodoro);
                unlockPomodoroState();
            }
        }

        uint8_t webDhikrRequest = g_webDhikrRequest;
        g_webDhikrRequest = 0;
        if (webDhikrRequest > 0) {
            DhikrScreen::countTouch();
        }

        int16_t webVolumeRequest = g_webVolumeRequest;
        g_webVolumeRequest = -1;
        if (webVolumeRequest >= 0 && webVolumeRequest <= 100) {
            AzanManager::setVolume((uint8_t)webVolumeRequest);
        }

        bool touchPressed = ButtonHandler::isTouchPressed();
        bool touchStarted = ButtonHandler::isTouchStarted();
        bool touchLongPressed = ButtonHandler::isTouchLongPressed();
        if (touchStarted) AzanManager::playTouchBeep();
        if (g_currentScreen == SYS_SCREEN_DHIKR && touchPressed) {
            DhikrScreen::countTouch();
        }

        if (g_currentScreen == SYS_SCREEN_POMODORO &&
            touchLongPressed &&
            g_azanState != AZAN_PLAYING) {
            bool remainsPausedForAzan = false;
            if (lockPomodoroState()) {
                if (g_pomodoro.phase == POMODORO_IDLE) {
                    PomodoroManager::start(g_pomodoro);
                } else if (g_pomodoro.phase == POMODORO_WAITING_FOR_BREAK) {
                    PomodoroManager::reset(g_pomodoro);
                } else if (!g_pomodoro.pausedByAzan) {
                    PomodoroManager::togglePause(g_pomodoro);
                } else {
                    remainsPausedForAzan = true;
                }
                unlockPomodoroState();
            }
            if (remainsPausedForAzan) {
                Logger::info("POMODORO", "Timer remains paused until the azan pause ends.");
            }
        }

        if (g_currentScreen == SYS_SCREEN_QURAN &&
            touchLongPressed &&
            g_azanState != AZAN_PLAYING) {
            if (VoiceManager::isPlaying()) {
                VoiceManager::stopPlayback();
            } else {
                VoiceManager::playSurah(VoiceManager::getPlayingSurah());
            }
        }

        if (g_currentScreen == SYS_SCREEN_QIBLA &&
            touchLongPressed &&
            g_azanState != AZAN_PLAYING) {
            CompassManager::resetCalibration();
        }

        if (touchPressed && g_azanState != AZAN_PLAYING) {
            if (lockPomodoroState()) {
                if (g_pomodoro.phase == POMODORO_WAITING_FOR_BREAK) {
                    PomodoroManager::startBreak(g_pomodoro);
                }
                if (g_currentScreen == SYS_SCREEN_POMODORO &&
                    g_pomodoro.phase == POMODORO_PAUSED &&
                    !g_pomodoro.pausedByAzan) {
                    PomodoroManager::togglePause(g_pomodoro);
                }
                unlockPomodoroState();
            }
        }

        if (touchPressed && g_azanState == AZAN_PLAYING) {
            g_azanStopRequested = true;
        }

        if (touchPressed && g_azanState != AZAN_PLAYING) {
            changeScreen((SystemScreen)((g_currentScreen + 1) % SYS_SCREEN_COUNT),
                         true);
        }

        // Refresh Qiblah more often so compass movement feels immediate.
        const unsigned long screenNow = millis();
        if (g_currentScreen == SYS_SCREEN_QIBLA) {
            CompassManager::update();
        }
        const unsigned long screenUpdateInterval =
            g_currentScreen == SYS_SCREEN_QIBLA ? 30UL : 100UL;
        if (screenNow - lastScreenUpdateMs >= screenUpdateInterval) {
            lastScreenUpdateMs = screenNow;
            ScreenRouter::update(g_currentScreen);
        }

        // Auto-slide logic for Dhikr screen (100 seconds)
        if (g_currentScreen == SYS_SCREEN_DHIKR &&
            g_azanState != AZAN_PLAYING &&
            (millis() - g_screenStartMs >= 100000)) {
            changeScreen(SYS_SCREEN_PRAYER_FOCUS);
        }

        const uint32_t displayTaskIntervalMs =
            g_currentScreen == SYS_SCREEN_QIBLA ? 20U : 50U;
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(displayTaskIntervalMs));
    }
}

// ============================================================
//  TASK: Scheduler
//  Handles prayer time checks, azan triggering, shake
//  detection, Pomodoro ticks, and voice processing.
// ============================================================

void taskScheduler(void* param) {
    TickType_t lastWake = xTaskGetTickCount();
    PomodoroPhase previousPomodoroPhase = POMODORO_IDLE;
    if (lockPomodoroState()) {
        previousPomodoroPhase = g_pomodoro.phase;
        unlockPomodoroState();
    }
    Settings taskSettings = g_settings;

    for (;;) {
        if (g_settingsMutex &&
            xSemaphoreTake(g_settingsMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            taskSettings = g_settings;
            xSemaphoreGive(g_settingsMutex);
        }

        // Update shake detector
        ShakeDetector::update();

        const bool manualAzanRequest = g_webAzanStartRequested;
        g_webAzanStartRequested = false;
        DailyPrayers prayerSnapshot;
        bool prayerReadySnapshot = false;
        const bool havePrayerSnapshot = lockPrayerData();
        if (havePrayerSnapshot) {
            prayerSnapshot = g_todayPrayers;
            prayerReadySnapshot = g_prayerReady;
            unlockPrayerData();
        }
        const bool scheduledAzanRequest = havePrayerSnapshot && prayerReadySnapshot &&
            taskSettings.azanEnabled &&
            PrayerManager::isAzanTime(prayerSnapshot);
        if (g_azanState == AZAN_IDLE &&
            (scheduledAzanRequest || manualAzanRequest)) {
            const PrayerName prayer = prayerReadySnapshot
                ? PrayerManager::getCurrentPrayerName()
                : PRAYER_FAJR;
            if (AzanManager::play(prayer)) {
                g_azanState = AZAN_PLAYING;

                if (lockPomodoroState()) {
                    if (g_pomodoro.phase == POMODORO_FOCUS ||
                        g_pomodoro.phase == POMODORO_SHORT_BREAK ||
                        g_pomodoro.phase == POMODORO_LONG_BREAK) {
                        PomodoroManager::pauseForAzan(g_pomodoro);
                    }
                    unlockPomodoroState();
                }
            }
        }

        bool shakeDetected = ShakeDetector::isShakeDetected();
        bool touchStopRequested = g_azanStopRequested;
        g_azanStopRequested = false;
        if (g_azanState == AZAN_PLAYING && (shakeDetected || touchStopRequested)) {
            AzanManager::stop();
            g_azanState = AZAN_IDLE;
            resumePomodoroAfterAzan();
        } else if (shakeDetected && g_azanState != AZAN_PLAYING) {
            if (g_currentScreen == SYS_SCREEN_QURAN) {
                if (VoiceManager::isPlaying()) {
                    VoiceManager::stopPlayback();
                }
            } else if (g_currentScreen == SYS_SCREEN_POMODORO) {
                if (lockPomodoroState()) {
                    switch (g_pomodoro.phase) {
                        case POMODORO_IDLE:
                            PomodoroManager::start(g_pomodoro);
                            break;
                        case POMODORO_FOCUS:
                        case POMODORO_SHORT_BREAK:
                        case POMODORO_LONG_BREAK:
                            PomodoroManager::togglePause(g_pomodoro);
                            break;
                        case POMODORO_PAUSED:
                            if (!g_pomodoro.pausedByAzan) {
                                PomodoroManager::togglePause(g_pomodoro);
                            }
                            break;
                        case POMODORO_WAITING_FOR_BREAK:
                        default:
                            break;
                    }
                    unlockPomodoroState();
                }
            }
        }

        // Check if azan finished naturally
        if (g_azanState == AZAN_PLAYING && !AzanManager::isPlaying()) {
            g_azanState = AZAN_IDLE;
            resumePomodoroAfterAzan();
        }

        // Update prayer countdown & prohibited windows continuously
        publishNextPrayerData(taskSettings);

        // Update Pomodoro timer
        PomodoroState pomodoroSnapshot;
        bool focusStarted = false;
        bool focusCompleted = false;
        bool breakCompleted = false;
        if (lockPomodoroState()) {
            PomodoroManager::update(g_pomodoro);
            pomodoroSnapshot = g_pomodoro;
            focusStarted = pomodoroSnapshot.phase == POMODORO_FOCUS &&
                previousPomodoroPhase != POMODORO_FOCUS &&
                previousPomodoroPhase != POMODORO_PAUSED;
            focusCompleted = previousPomodoroPhase == POMODORO_FOCUS &&
                pomodoroSnapshot.phase == POMODORO_WAITING_FOR_BREAK;
            breakCompleted =
                (previousPomodoroPhase == POMODORO_SHORT_BREAK ||
                 previousPomodoroPhase == POMODORO_LONG_BREAK) &&
                pomodoroSnapshot.phase == POMODORO_FOCUS;
            previousPomodoroPhase = pomodoroSnapshot.phase;
            unlockPomodoroState();
        }
        if (focusStarted) {
            PomodoroStats::recordSessionStarted();
        }
        if (focusCompleted) {
            PomodoroStats::recordFocusCompleted(pomodoroSnapshot.focusMinutes);
            AzanManager::playPomodoroBeep();
        } else if (breakCompleted) {
            AzanManager::playPomodoroBeep();
        }

        // Update voice state machine
        VoiceManager::update(g_voiceState);

        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(50));
    }
}

// ============================================================
//  TASK: Network
//  Handles periodic data refresh: weather, prayer cache,
//  NTP re-sync, and WiFi reconnection.
// ============================================================

void taskNetwork(void* param) {
    bool networkServicesInitialized = g_wifiConnected;
    const unsigned long taskStartedMs = millis();
    unsigned long lastWeatherUpdate = networkServicesInitialized
        ? taskStartedMs : 0;
    unsigned long lastPrayerFetch = networkServicesInitialized
        ? taskStartedMs : 0;
    unsigned long lastPrayerUpdate = networkServicesInitialized
        ? taskStartedMs : 0;
    unsigned long lastNtpSync = networkServicesInitialized
        ? taskStartedMs : 0;
    unsigned long lastCacheCleanup = 0;
    bool initialCacheCleanupPending = g_timesynced;
    bool wasWifiConnected = g_wifiConnected;
    Settings taskSettings = g_settings;

    for (;;) {
        unsigned long now = millis();
        if (g_settingsMutex &&
            xSemaphoreTake(g_settingsMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            taskSettings = g_settings;
            xSemaphoreGive(g_settingsMutex);
        }

        WifiManager::isConnecting();

        // Reconnect WiFi if needed
        if (WiFi.status() != WL_CONNECTED) {
            g_wifiConnected = WifiManager::reconnect();
        } else {
            g_wifiConnected = true;
        }

        const bool wifiJustConnected = g_wifiConnected && !wasWifiConnected;
        if (wifiJustConnected) {
            WebServerManager::refreshNetworkInterfaces();
        }
        wasWifiConnected = g_wifiConnected;

        if (WifiManager::shouldRestartAfterConnection()) {
            Serial.println("[MAIN] Router connection verified; restarting to apply saved Wi-Fi credentials.");
            vTaskDelay(pdMS_TO_TICKS(1200));
            ESP.restart();
        }

        const bool quranScreenActive =
            g_currentScreen == SYS_SCREEN_QURAN ||
            VoiceManager::isCloudRequestBusy();
        static bool networkWorkWasDeferred = false;
        if (quranScreenActive != networkWorkWasDeferred) {
            networkWorkWasDeferred = quranScreenActive;
            Serial.println(quranScreenActive
                ? "[MAIN] Deferring background network and cache work for Quran/Gemini voice work."
                : "[MAIN] Resuming background network and cache work.");
        }

        if (g_wifiConnected && WiFi.status() == WL_CONNECTED &&
            !quranScreenActive) {
            g_backgroundNetworkBusy = true;
            if (!networkServicesInitialized || wifiJustConnected) {
                Serial.println(wifiJustConnected
                    ? "[MAIN] WiFi restored; synchronizing clock and cached data."
                    : "[MAIN] WiFi connected; initializing online services.");
                g_timesynced = WifiManager::syncNTP(taskSettings);
                g_prayerRefreshing = true;
                const bool prayerReady = PrayerManager::refresh(taskSettings);
                setPrayerReady(prayerReady);
                g_prayerRefreshing = false;
                if (prayerReady) {
                    publishPrayerData(taskSettings);
                    publishCalendarData();
                }
                g_weatherRefreshing = true;
                g_weatherReady = WeatherManager::update(taskSettings, g_weather);
                g_weatherRefreshing = false;
                networkServicesInitialized = true;
                initialCacheCleanupPending = g_timesynced;
                lastPrayerUpdate = millis();
                lastPrayerFetch = lastPrayerUpdate;
                lastWeatherUpdate = lastPrayerUpdate;
                lastNtpSync = lastPrayerUpdate;
            }

            if (initialCacheCleanupPending) {
                CacheManager::cleanExpired(CACHE_MAX_AGE_DAYS);
                lastCacheCleanup = now;
                initialCacheCleanupPending = false;
            }

            if (g_ntpSyncRequested) {
                g_ntpSyncRequested = false;
                g_timesynced = WifiManager::syncNTP(taskSettings);
                lastNtpSync = millis();
            }

            if (g_locationRefreshRequested) {
                g_locationRefreshRequested = false;
                g_prayerRefreshing = true;
                const bool prayerReady = PrayerManager::refresh(taskSettings);
                setPrayerReady(prayerReady);
                g_prayerRefreshing = false;
                if (prayerReady) {
                    publishPrayerData(taskSettings);
                    publishCalendarData();
                }
                lastPrayerUpdate = millis();
                lastPrayerFetch = lastPrayerUpdate;
            }

            if (g_weatherRefreshRequested) {
                g_weatherRefreshRequested = false;
                g_weatherRefreshing = true;
                g_weatherReady = WeatherManager::update(taskSettings, g_weather);
                g_weatherRefreshing = false;
                lastWeatherUpdate = millis();
            }

            if (!PrayerManager::isLiveSynced() &&
                (now - lastPrayerUpdate) >= 8000UL) {
                g_prayerRefreshing = true;
                if (PrayerManager::refresh(taskSettings)) {
                    setPrayerReady(true);
                    publishPrayerData(taskSettings);
                    publishCalendarData();
                    lastPrayerFetch = millis();
                    Serial.println("[MAIN] Live prayer data fetched from Aladhan API.");
                }
                g_prayerRefreshing = false;
                lastPrayerUpdate = now;
            }

            if ((now - lastPrayerFetch) >= PRAYER_FETCH_INTERVAL) {
                g_prayerRefreshing = true;
                const bool prayerReady = PrayerManager::refresh(taskSettings);
                setPrayerReady(prayerReady);
                g_prayerRefreshing = false;
                if (prayerReady) {
                    publishPrayerData(taskSettings);
                    publishCalendarData();
                }
                lastPrayerFetch = millis();
                lastPrayerUpdate = lastPrayerFetch;
            }

            // Refresh weather
            if ((now - lastWeatherUpdate) >= WEATHER_UPDATE_INTERVAL || lastWeatherUpdate == 0) {
                g_weatherRefreshing = true;
                if (WeatherManager::update(taskSettings, g_weather)) {
                    g_weatherReady = true;
                }
                g_weatherRefreshing = false;
                lastWeatherUpdate = now;
            }

            // Refresh prayer & prohibited window status every minute
            if ((now - lastPrayerUpdate) >= PRAYER_UPDATE_INTERVAL || lastPrayerUpdate == 0) {
                publishPrayerData(taskSettings);
                publishCalendarData();
                lastPrayerUpdate = now;
            }

            // NTP re-sync
            const unsigned long ntpRetryInterval = g_timesynced
                ? NTP_SYNC_INTERVAL
                : 5UL * 60UL * 1000UL;
            if ((now - lastNtpSync) >= ntpRetryInterval) {
                g_timesynced = WifiManager::syncNTP(taskSettings);
                lastNtpSync = now;

                if (g_timesynced &&
                    (lastCacheCleanup == 0 ||
                     (now - lastCacheCleanup) >= CACHE_CLEANUP_INTERVAL)) {
                    CacheManager::cleanExpired(CACHE_MAX_AGE_DAYS);
                    lastCacheCleanup = now;
                }
            }
            g_backgroundNetworkBusy = false;
        }

        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

// ============================================================
//  TASK: Audio
//  High priority task feeds MP3 decoders and I2S audio playback.
// ============================================================

void taskAudio(void* param) {
    for (;;) {
        AzanManager::update();
        // Give time back to RTOS, small delay is enough to prevent WDT resets
        // while maintaining smooth playback.
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

void taskVoice(void* param) {
    Settings taskSettings = g_settings;
    for (;;) {
        if (g_settingsMutex &&
            xSemaphoreTake(g_settingsMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            taskSettings = g_settings;
            xSemaphoreGive(g_settingsMutex);
        }
        VoiceManager::processPending(taskSettings);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
