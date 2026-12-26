#ifndef VOICE_MANAGER_H
#define VOICE_MANAGER_H

#include "core/types.h"

// ============================================================
//  VOICE MANAGER
//  Handles INMP441 voice recording, optional cloud recognition,
//  and Quran audio playback.
// ============================================================

namespace VoiceManager {
    // Initialize I2S microphone
    void init();

    // Begin the adaptive Surah-selection listening window.
    void startListening();
    void restartListening();

    void enterSurahScreen(uint32_t listenDelayMs = 0);
    void leaveSurahScreen();

    // Update state machine (recording -> processing -> playing)
    void update(VoiceState& state);
    void processPending(const Settings& settings);
    bool queueDashboardRecognition(const char* transcript, uint32_t& requestId);
    // Takes ownership of audio only when the request is successfully queued.
    bool queueDashboardAudioRecognition(uint8_t* audio, size_t audioLength,
                                        const char* mimeType,
                                        const char* language,
                                        uint32_t& requestId);
    const char* getDashboardRecognition(uint32_t requestId,
                                        uint8_t& surahNumber);
    bool queueDashboardLiveToken(uint32_t& requestId);
    const char* getDashboardLiveToken(uint32_t requestId, char* token,
                                      size_t tokenCapacity);

    // Stop current playback
    void stopPlayback();

    // Surah queries
    uint8_t getRecognizedSurah();
    const char* getSurahName(uint8_t number);
    uint8_t getPlayingSurah();
    bool wasLastSelectionVoiceRecognized();
    const char* getStatusText();

    // State queries
    bool isListening();
    bool isProcessing();
    bool isCloudRequestBusy();
    bool isPlaying();
    bool hasError();

    // Surah navigation and manual control
    void selectSurah(int number);
    void nextSurah();
    void prevSurah();
    bool playSurah(int number);
}

#endif // VOICE_MANAGER_H
