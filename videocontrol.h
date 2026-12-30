#pragma once

#include <atomic>
#include <mutex>
#include <vdr/osd.h>
#include <vdr/player.h>
#include <vdr/tools.h>

class VideoPlayer : public cPlayer {
public:
    explicit VideoPlayer();
    ~VideoPlayer() override;

    void Pause();
    void Resume();

    // MSE: the transcoder doesn't restart the stream after a pause, keep the data
    void SetMse(bool on) { mse = on; }

    void PlayPacket(uint8_t *buffer, int len);
    static void SetVideoSize(int x, int y, int width, int height);
    static void setVideoFullscreen();

    // The current player goes below a menu of VDR. The skin may have scaled the
    // picture for its menu already, the end of the player doesn't change it.
    static void KeepVideoSize() { keepVideoSize = true; }

    // Coordinate space the browser reports video geometry in, which is the
    // size it renders at (cefbrowser -z).
    static void SetBrowserSize(int width, int height);

    void ResetVideo(bool newVideo = false);
    static bool SelectTrack(bool subtitle, int index);

    bool hasTsError() { return tsError; };

    // playback status for the browser
    enum { STATE_PLAYING = 0, STATE_PAUSED = 1, STATE_BUFFERING = 2, STATE_ENDED = 3 };

    // the transcoder has sent the whole stream
    void SetEndOfStream();

    // position in ms of the displayed picture since the (re)start of the stream, -1 if unknown
    void GetStatus(int64_t &position, int &state);

protected:
    void Activate(bool On) override;

private:
    static void calcVideoPosition(int x, int y, int w, int h, int *newx, int *newy, int *newwidth, int *newheight);

    bool PlayData(uint8_t *data, int len);
    void ScanPts(const uint8_t *data, int len);
    void ResetStatus();
    void SelectPendingTracks();

private:
    static std::atomic<bool> keepVideoSize;

    bool pause;
    bool mse;
    bool tsError;
    bool tsPlayed;

    // status
    int64_t firstPts;
    int64_t lastPts;
    bool endOfStream;
    int64_t lastStc;
    cTimeMs stcStall;      // time since the STC has changed
    cTimeMs lastData;      // time since the last packets

    // tracks selected by the application before the tracks of the stream are known, -1: none
    int pendingAudio;
    int pendingSubtitle;
};

extern VideoPlayer *videoPlayer;

// protects videoPlayer and the page of the player
extern std::recursive_mutex playerMutex;