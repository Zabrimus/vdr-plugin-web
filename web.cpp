/*
 * web.c: A plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 * $Id$
 */

#include <getopt.h>
#include <vdr/plugin.h>
#include <vdr/remote.h>
#include <vdr/tools.h>
#include <vdr/videodir.h>
#include <Magick++.h>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <chrono>
#include <atomic>

#include <memory>
#include "web.h"
#include "commit.h"
#include "BrowserClient.h"
#include "TransportBuffer.h"
#include "ini.h"
#include "webosdpage.h"
#include "status.h"
#include "videocontrol.h"
#include "debuglog.h"
#include "hbbtvhint.h"
#include "setup.h"
#include "streamevent.h"
#include "downloadmenu.h"

#define TSDIR  "%s/web/%s/%4d-%02d-%02d.%02d.%02d.%d-%d.rec"

TThreadedServer *thriftServer;

static const char *MAINMENUENTRY = "Web";
static char *MAINMENUENTRYALT = nullptr;

bool saveTS;
char* currentTSFilename;
char *currentTSDir;

std::string browserIp;
int browserPort;

std::string transcoderIp;
int transcoderPort;

std::string vdrIp;
int vdrPort;

bool bindAll;

cHbbtvDeviceStatus *hbbtvDeviceStatus;

VideoPlayer* videoPlayer = nullptr;

std::string videoInfo;

BrowserClient* browserClient;

enum OSD_COMMAND {
    // normal commands
    OPEN,
    REOPEN,
    CLOSE,

    // start specific applications
    MAIN,
    M3U,
    URL,

    // the download menu, during a video the selection and the page afterwards
    DOWNLOADS,
    DOWNLOAD_SELECT,
    SHOW_PLAYER_PAGE
};

OSD_COMMAND nextOsdCommand = OPEN;

// The page is closed while another program uses the output device (SVDRP HIDE and SHOW).
// The browser keeps the application.
static std::atomic<bool> pageHidden(false);
bool useOutputDeviceScale = false;
bool useDummyOsd = false;

bool measureOsd = false;

int nr = 0;

int lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight;

// parameters for calling application
std::string param_url;
std::string param_m3uContent;
std::string param_userAgent;
std::string param_referrer;
std::string param_cookie;

void createTSFileName() {
    if (currentTSFilename != nullptr) {
        delete currentTSFilename;
        currentTSFilename = nullptr;
    }

    if (currentTSDir != nullptr) {
        delete currentTSDir;
        currentTSDir = nullptr;
    }

    time_t now = time(nullptr);
    struct tm tm_r;
    struct tm *t = localtime_r(&now, &tm_r);

    currentTSDir = strdup(cString::sprintf(TSDIR, cVideoDirectory::Name(), *cString::sprintf("%lu", now), t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, 0, 0));
    currentTSFilename = strdup(cString::sprintf("%s/00001.ts", currentTSDir));
}

extern WebOSDPage *playerWebOsdPage;

// videoPlayer is used by the thrift worker threads and cRegularWorker
std::recursive_mutex playerMutex;

// Returns true if c is the currently launched cControl
static bool isCurrentControl(cControl *c) {
#if VDRVERSNUM >= 20803
    // cControl::Control() gives up after 100ms outside the main thread
    for (int i = 0; i < 20; ++i) {
        cMutexLock controlLock;
        bool lockedOtherwise = false;
        cControl *current = cControl::Control(controlLock, true, &lockedOtherwise);
        if (!lockedOtherwise) {
            return current == c;
        }
    }
    return false;
#else
    cMutexLock controlLock;
    return cControl::Control(controlLock, true) == c;
#endif
}

// Removes the player page and the video player together. The page must not
// keep a dangling cControl::player, and an existing page must not be passed to
// cControl::Launch() again, because Launch() deletes the current control first.
// The caller holds playerMutex.
static void releasePlayerLocked() {
    WebOSDPage *page = playerWebOsdPage;
    if (page != nullptr) {
        page->SetPlayer(nullptr);

        if (isCurrentControl(page)) {
            cControl::Shutdown();
        } else {
            delete page;
        }
    }

    if (videoPlayer != nullptr) {
        VideoPlayer *copy = videoPlayer;
        videoPlayer = nullptr;
        delete copy;
    }
}

static void releasePlayer() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);
    releasePlayerLocked();
}

// A job of a thrift thread for the main thread of VDR
static std::mutex mainThreadMutex;
static std::condition_variable mainThreadCondition;
static std::function<void()> mainThreadJob;

// called by MainThreadHook()
static void runMainThreadJob() {
    std::lock_guard<std::mutex> lock(mainThreadMutex);
    if (mainThreadJob) {
        mainThreadJob();
        mainThreadJob = nullptr;
        mainThreadCondition.notify_all();
    }
}

// set from the close of the application until the next one is opened
static std::atomic<bool> videoWindowClosed(false);

// The application had a video window and a menu of VDR has closed it: fullscreen after the
// menu, the skin may have scaled the picture for its menu (only used by the main thread)
static bool fullscreenAfterMenu = false;

static void restoreFullscreen() {
    if (fullscreenAfterMenu) {
        fullscreenAfterMenu = false;
        VideoPlayer::setVideoFullscreen();
    }
}

// --dummyosd: a menu of VDR above a video ends the application. This is called at the end
// of each pass of the main loop. An own object as menu of VDR (a dummy OSD) would get the
// Menu key too, but then VDR takes no notice of the player: the pause key started a recording.
static void closeVideoBelowMenu() {
    if (!useDummyOsd) {
        return;
    }

    if (dynamic_cast<cSkinDisplayMenu *>(cSkinDisplay::Current()) == nullptr) {
        restoreFullscreen();
        return;
    }

    // a call of the plugin closes the menu first
    if (nextOsdCommand != OPEN) {
        return;
    }

    // A thrift thread may delete the page at the same time (releasePlayer). It may also wait
    // for the main thread with this lock: don't wait here, the next pass tries it again.
    std::unique_lock<std::recursive_mutex> lock(playerMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return;
    }

    // only a launched page: VDR would keep a pointer to a page deleted otherwise
    cMutexLock controlLock;
    cControl *control = cControl::Control(controlLock, true);

    // the page is hidden while the menu of the downloads is open
    if (control != nullptr && control == playerWebOsdPage && !playerWebOsdPage->isHidden()) {
        dsyslog("[vdrweb] a menu has been opened, close the video");

        // cRegularWorker deletes the player later, the browser may still send a window
        VideoPlayer::KeepVideoSize();
        videoWindowClosed = true;
        fullscreenAfterMenu = lastVideoWidth > 0 && lastVideoHeight > 0;
        lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;

        cControl::Shutdown();
    }
}

// The caller holds playerMutex: there is only one job, and it must not lock playerMutex.
static void runInMainThread(const std::function<void()> &job) {
    std::unique_lock<std::mutex> lock(mainThreadMutex);
    mainThreadJob = job;

    // wakes up the main loop, without a plugin to call the key does nothing
    cRemote::Put(k_Plugin);

    if (!mainThreadCondition.wait_for(lock, std::chrono::seconds(3), [] { return !mainThreadJob; })) {
        // the main thread is busy (e.g. a dialog waits for a key) or VDR ends
        esyslog("[vdrweb] the main thread doesn't respond, start the player without it");
        mainThreadJob = nullptr;
        lock.unlock();
        job();
    }
}

// Starts a new page and player, an existing one is replaced. The caller holds playerMutex.
// In between VDR has no programme: its main loop would switch back to the live channel,
// and the transfer mode of that would delete the new page. So the main thread does it.
static void startPlayer() {
    runInMainThread([] {
        // remove a player page left over from the previous video
        releasePlayerLocked();

        WebOSDPage *page = WebOSDPage::Create(useOutputDeviceScale, PLAYER);
        page->Display();

        videoPlayer = new VideoPlayer();
        page->SetPlayer(videoPlayer);

        cControl::Launch(page);
        cControl::Attach();
    });
}

void stopVideo() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        // The application stays open. Until VDR shows its page again there is
        // neither a page nor a player: IsWebActive() must not report the end of
        // the application to the browser meanwhile, it would close it.
        nextOsdCommand = REOPEN;

        releasePlayer();

        // The player switches to full screen when it goes, but the application
        // stays open: show TV again where the application last placed the video.
        // It may have done so already while the video was still playing.
        if (lastVideoWidth > 0 && lastVideoHeight > 0) {
            VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
        }

        cRemote::CallPlugin("web");
    }
}

// The browser sends some frames after the page has been closed: log it only once
// until a page is open again.
static std::atomic<bool> missingPageLogged(false);

static void logMissingPage(const char *request) {
    if (!missingPageLogged.exchange(true)) {
        dsyslog("[vdrweb] %s: OSD update while no page is open", request);
    }
}

inline OperationFailed createException(int code, std::string reason) {
    OperationFailed io;
    io.code = code;
    io.reason = reason;

    return io;
}

VdrPluginWebServer::~VdrPluginWebServer() {
}

void VdrPluginWebServer::ping() {
}

bool VdrPluginWebServer::ProcessOsdUpdate(const ProcessOsdUpdateType &input) {
    DEBUGLOG("[vdrweb] VdrPluginWebServer::ProcessOsdUpdate");

    VideoPlayer::SetBrowserSize(input.disp_width, input.disp_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdUpdate");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawImage((uint8_t*)input.data.c_str(), input.disp_width, input.disp_height, input.x, input.y, input.width, input.height)) {
        throw createException(400, "ProcessOsdUpdate failed");
    }

    return true;
}

bool VdrPluginWebServer::ProcessOsdUpdateQOI(const ProcessOsdUpdateQOIType &input) {
    DEBUGLOG("[vdrweb] VdrPluginWebServer::ProcessOsdUpdateQOI");

    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdUpdate");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawImageQOI(input.image_data, input.render_width, input.render_height, input.x, input.y)) {
        throw createException(400, "ProcessOsdUpdate failed");
    }

    return true;
}

bool VdrPluginWebServer::ProcessTSPacket(const ProcessTSPacketType &input) {
    // DEBUGLOG("VdrPluginWebServer::ProcessTSPacket");

    if (saveTS) {
        FILE* f = fopen(currentTSFilename, "a");
        if (f != nullptr) {
            fwrite((uint8_t *)input.ts.c_str(), input.ts.length(), 1, f);
            fclose(f);
        }
    }

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->PlayPacket((uint8_t *) input.ts.c_str(), (int) input.ts.length());

        /*
        if (videoPlayer && videoPlayer->hasTsError()) {
            // stop video streaming
            stopVideo();
            browserClient->StopVideo("VideoPlayer is null or ts stream has errors");
        }
        */
    } else {
        // No video Player? Stop streaming
        stopVideo();
    }

    return true;
}

bool VdrPluginWebServer::StartVideo(const StartVideoType &input) {
    dsyslog("[vdrweb] StartVideo received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (pageHidden) {
        // the output device belongs to another program
        isyslog("[vdrweb] StartVideo ignored, the page is hidden");
        return false;
    }

    // a following ResetVideo with the same format only clears the device
    videoInfo = input.videoInfo;

    // an application is in use again
    videoWindowClosed = false;

    nextOsdCommand = CLOSE;
    cRemote::CallPlugin("web");

    startPlayer();
    videoPlayer->SetMse(input.mse);

    // The application sends the window of the video before its start. The removed player
    // of the previous video has switched to full screen again.
    if (lastVideoWidth > 0 && lastVideoHeight > 0) {
        VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    }

    if (saveTS) {
        // create directory if necessary
        createTSFileName();
        if (!MakeDirs(currentTSDir, true)) {
            esyslog("[vdrweb]: can't create directory %s", currentTSDir);
        }
    }

    return true;
}

bool VdrPluginWebServer::StopVideo() {
    dsyslog("[vdrweb] StopVideo received");

    stopVideo();
    return true;
}

bool VdrPluginWebServer::PauseVideo() {
    dsyslog("[vdrweb] PauseVideo received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->Pause();
    }

    return true;
}

bool VdrPluginWebServer::ResumeVideo() {
    dsyslog("[vdrweb] ResumeVideo received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->Resume();
    }

    return true;
}

bool VdrPluginWebServer::Seeked() {
    dsyslog("[vdrweb] Seeked received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->ResetVideo();
    }

    return true;
}

// Like on a TV: without the application the video is fullscreen again, and the
// window of the application doesn't apply to the next one.
// The window is kept for the application shown again (REOPEN, e.g. after the downloads).
static cRect closedVideoWindow;

void CloseVideoWindow() {
    // the page is closed for a video of the application (CLOSE), not left
    if (nextOsdCommand == CLOSE || playerWebOsdPage != nullptr) {
        return;
    }

    dsyslog("[vdrweb] the application is closed, the video is fullscreen again");
    closedVideoWindow.Set(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    videoWindowClosed = true;
    lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;
    VideoPlayer::setVideoFullscreen();
}

bool VdrPluginWebServer::VideoSize(const VideoSizeType &input) {
    dsyslog("[vdrweb] Incoming request /VideoSize with x %d, y %d, width %d, height %d", input.x, input.y, input.w, input.h);

    // the browser may still send the window after the application has been closed
    if (videoWindowClosed) {
        dsyslog("[vdrweb] VideoSize ignored, the application is closed");
        return true;
    }

    lastVideoX = input.x;
    lastVideoY = input.y;
    lastVideoWidth = input.w;
    lastVideoHeight = input.h;

    VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);

    return true;
}

bool VdrPluginWebServer::VideoFullscreen() {
    dsyslog("[vdrweb] VideoFullscreen received");

    // it is fullscreen already, or scaled by the skin for a menu
    if (videoWindowClosed) {
        return true;
    }

    lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;
    VideoPlayer::setVideoFullscreen();

    return true;
}

bool VdrPluginWebServer::ResetVideo(const ResetVideoType &input) {
    dsyslog("[vdrweb] ResetVideo received: Coords x=%d, y=%d, w=%d, h=%d", lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);

    if (saveTS) {
        // create directory if necessary
        createTSFileName();
        if (!MakeDirs(currentTSDir, true)) {
            esyslog("[vdrweb]: can't create directory %s", currentTSDir);
        }
    }

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        // TODO: Compare saved videoInfo with new value to determine
        //   if DeviceClear is sufficient or a complete reset is necessary

        dsyslog("[vdrweb] video change from %s to %s", videoInfo.c_str(), input.videoInfo.c_str());

        if (videoInfo != input.videoInfo) {
            dsyslog("[vdrweb] Device res requested, because of a video format change");
            // videoPlayer->ResetVideo();
            startPlayer();
        } else {
            dsyslog("[vdrweb] Device reset is sufficent, because video format does not change");
            videoPlayer->ResetVideo(true);
        }

        videoPlayer->SetMse(input.mse);
        VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    } else {
        // TODO: Is it necessary to create a new Player?
        esyslog("[vdrweb] ResetVideo called, but videoPlayer is null");
    }

    videoInfo = input.videoInfo;

    return true;
}

bool VdrPluginWebServer::SelectAudioTrack(const SelectAudioTrackType &input) {
    dsyslog("[vdrweb] SelectAudioTrack received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    // also for live TV (video/broadcast), the tracks belong to the device
    return VideoPlayer::SelectTrack(false, atoi(input.audioTrack.c_str()));
}

bool VdrPluginWebServer::IsWebActive() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);
    // REOPEN: the page of the application is shown again after a video (stopVideo)
    return (WebOSDPage::Get() != nullptr) || (videoPlayer != nullptr) || nextOsdCommand == REOPEN || pageHidden;
}

bool VdrPluginWebServer::SelectSubtitleTrack(const SelectSubtitleTrackType &input) {
    dsyslog("[vdrweb] SelectSubtitleTrack received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    return VideoPlayer::SelectTrack(true, atoi(input.subtitleTrack.c_str()));
}

bool VdrPluginWebServer::EndOfStream() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->SetEndOfStream();
    }

    return true;
}

bool VdrPluginWebServer::OsdEmpty(const OsdEmptyType &input) {
    WebOSDPage::SetEmpty(input.empty);
    return true;
}

bool VdrPluginWebServer::ProcessOsdShm(const ProcessOsdShmType &input) {
    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // the frame is dropped, false would switch the browser to thrift
        logMissingPage("ProcessOsdShm");
        return true;
    }
    missingPageLogged = false;

    return page->drawShmFrame(input);
}

// setChannel() of an application: VDR switches the channel in the main thread
static std::mutex switchMutex;
static std::condition_variable switchCondition;
static int switchNumber = 0;        // the requested channel, 0: none
static int switchDirection = 0;     // nextChannel(): 1, prevChannel(): -1
static bool switchDone = false;
static bool switchResult = false;

bool VdrPluginWebServer::SwitchChannel(const SwitchChannelType &input) {
    int number = 0;
    if (input.direction == 0) {
        LOCK_CHANNELS_READ
        const cChannel *channel = nullptr;

        if (!input.channelId.empty()) {
            channel = Channels->GetByChannelID(tChannelID::FromString(input.channelId.c_str()));
        }

        // the same service may be received from several sources: the one of the current channel
        if (channel == nullptr && input.sid > 0) {
            const cChannel *current = Channels->GetByNumber(cDevice::CurrentChannel());
            for (const cChannel *c = Channels->First(); c != nullptr; c = Channels->Next(c)) {
                if (c->GroupSep() || c->Nid() != input.onid || c->Tid() != input.tsid || c->Sid() != input.sid) {
                    continue;
                }
                if (channel == nullptr || (current != nullptr && c->Source() == current->Source() && channel->Source() != current->Source())) {
                    channel = c;
                }
            }
        }

        if (channel != nullptr) {
            number = channel->Number();
        }
    }

    if (number == 0 && input.direction == 0) {
        isyslog("[vdrweb] SwitchChannel: unknown channel %s %d.%d.%d", input.channelId.c_str(), input.onid, input.tsid, input.sid);
        return false;
    }

    std::unique_lock<std::mutex> lock(switchMutex);
    switchNumber = number;
    switchDirection = input.direction;
    switchDone = false;

    if (!switchCondition.wait_for(lock, std::chrono::seconds(5), [] { return switchDone; })) {
        switchNumber = 0;
        switchDirection = 0;
        esyslog("[vdrweb] SwitchChannel: channel %d (direction %d) not switched in time", number, input.direction);
        return false;
    }

    return switchResult;
}

// The next (previous) available channel like the channel keys of VDR, 0: none.
// cDevice::SwitchChannel(Direction) can't be used, it deletes the player of the plugin.
static int NeighbourChannel(int direction) {
    LOCK_CHANNELS_READ

    int current = cDevice::CurrentChannel();
    int step = direction > 0 ? 1 : -1;
    bool wrapped = false;
    int number = current + step;

    while (true) {
        const cChannel *channel = Channels->GetByNumber(number, step);

        if (channel == nullptr) {
            // the end of the list
            if (!Setup.ChannelsWrap || wrapped) {
                return 0;
            }
            wrapped = true;
            number = step > 0 ? 1 : Channels->MaxNumber();
            continue;
        }

        // once around
        if (channel->Number() == current) {
            return 0;
        }

        if (cDevice::GetDevice(channel, LIVEPRIORITY, true, true) != nullptr) {
            return channel->Number();
        }

        number = channel->Number() + step;
    }
}

static void SwitchChannelInMainThread() {
    int number;
    int direction;
    {
        std::lock_guard<std::mutex> lock(switchMutex);
        number = switchNumber;
        direction = switchDirection;
        switchNumber = 0;
        switchDirection = 0;
    }

    if (number == 0 && direction == 0) {
        return;
    }

    if (direction != 0) {
        number = NeighbourChannel(direction);
        dsyslog("[vdrweb] SwitchChannel: direction %d, channel %d", direction, number);
    }

    bool result = false;
    if (number != 0) {
        LOCK_CHANNELS_READ
        result = Channels->SwitchTo(number);
    }

    {
        std::lock_guard<std::mutex> lock(switchMutex);
        switchResult = result;
        switchDone = true;
    }
    switchCondition.notify_all();
}

bool VdrPluginWebServer::StreamEventFilter(const StreamEventFilterType &input) {
    dsyslog("[vdrweb] StreamEventFilter: component tag %d, %s", input.componentTag, input.enable ? "on" : "off");
    return StreamEventsRequest(input.componentTag, input.enable);
}

bool VdrPluginWebServer::ProcessOsdFrame(const ProcessOsdFrameType &input) {
    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdFrame");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawFrame(input)) {
        throw createException(400, "ProcessOsdFrame failed");
    }

    return true;
}

VdrPluginWebIf *VdrPluginWebCloneFactory::getHandler(const TConnectionInfo &connInfo) {
    std::shared_ptr<TSocket> sock = std::dynamic_pointer_cast<TSocket>(connInfo.transport);

    /*
    std::cout << "Incoming connection" << "\n";
    std::cout << "\tSocketInfo: "  << sock->getSocketInfo() << "\n";
    std::cout << "\tPeerHost: "    << sock->getPeerHost() << "\n";
    std::cout << "\tPeerAddress: " << sock->getPeerAddress() << "\n";
    std::cout << "\tPeerPort: "    << sock->getPeerPort() << "\n";
    */

    return new VdrPluginWebServer();
}

void VdrPluginWebCloneFactory::releaseHandler(CommonServiceIf* handler) {
    delete handler;
}

void startServer() {
    std::string listenIp = bindAll ? "0.0.0.0" : vdrIp;

    // one thread per connection: the clients keep their connections open, a fixed
    // pool of 4 workers blocks any further client (e.g. a new transcoder stream)
    thriftServer = new TThreadedServer(
            std::make_shared<VdrPluginWebProcessorFactory>(std::make_shared<VdrPluginWebCloneFactory>()),
            std::make_shared<TServerSocket>(listenIp, vdrPort),
            std::make_shared<TLargeBufferedTransportFactory>(),
            std::make_shared<TBinaryProtocolFactory>());

    thriftServer->serve();
}

cRegularWorker::cRegularWorker() {
}

cRegularWorker::~cRegularWorker() {
}

void cRegularWorker::Stop() {
    m_waitCondition.Broadcast();  // wakeup the thread
    Cancel(10);                   // wait up to 10 seconds for thread was stopping
}

void cRegularWorker::Action() {
    m_mutex.Lock();
    int loopSleep = 500; // do this every 1/2 second

    while (Running()) {
        m_waitCondition.TimedWait(m_mutex, loopSleep);

        bool sendStatus = false;
        int64_t position = -1;
        int state = 0;

        {
            std::lock_guard<std::recursive_mutex> lock(playerMutex);
            if (WebOSDPage::Get() == nullptr && videoPlayer != nullptr) {
                releasePlayer();
            }

            if (videoPlayer != nullptr) {
                videoPlayer->GetStatus(position, state);
                sendStatus = true;
            }
        }

        if (hbbtvDeviceStatus != nullptr) {
            hbbtvDeviceStatus->CheckProgramme();
        }

        // tell the browser what is really displayed, the transparent video in the
        // browser runs independently (position, end of video, buffering)
        if (sendStatus && browserClient != nullptr) {
            browserClient->PlayerStatus(position, state);
        }
    }
}

cPluginWeb::cPluginWeb() {
    // Initialize any member variables here.
    // DON'T DO ANYTHING ELSE THAT MAY HAVE SIDE EFFECTS, REQUIRE GLOBAL
    // VDR OBJECTS TO EXIST OR PRODUCE ANY OUTPUT!
    currentTSFilename = nullptr;
    saveTS = false;
    bindAll = false;
}

cPluginWeb::~cPluginWeb() {
}

const char *cPluginWeb::CommandLineHelp() {
    return "  -c file,     --config=file configuration file sockets.ini\n"
           "  -f,          --fastscale   used opengl to scale images\n"
           "  -o,          --dummyosd    the menu key closes the application while playing videos\n"
           "  -s,          --savets      Saves all incoming ts streams\n"
           "  -b,          --bindall     bind the web server to all interfaces\n"
           "  -n,          --name        Menu entry name\n"
           "  -m,          --measure     Logs the time from a key to the OSD frame and OSD statistics\n";
}

bool cPluginWeb::ProcessArgs(int argc, char *argv[]) {
    static struct option long_options[] = {
            { "config",      required_argument, nullptr, 'c' },
            { "fastscale",   optional_argument, nullptr, 'f' },
            { "dummyosd",    optional_argument, nullptr, 'o' },
            { "savets",      optional_argument, nullptr, 's' },
            { "bindall",     optional_argument, nullptr, 'b' },
            { "name",        optional_argument, nullptr, 'n' },
            { "measure",     no_argument,       nullptr, 'm' },
            { nullptr }
    };

    int c, option_index = 0;
    std::string configFilename;

    while ((c = getopt_long(argc, argv, "c:fosbn:m", long_options, &option_index)) != -1)
    {
        switch (c)
        {
            case 'c':
                configFilename = std::string(optarg);
                break;

            case 'f':
                useOutputDeviceScale = true;
                break;

            case 'o':
                useDummyOsd = true;
                break;

            case 's':
                saveTS = true;
                break;

            case 'b':
                bindAll = true;
                break;

            case 'm':
                measureOsd = true;
                break;

            case 'n':
                MAINMENUENTRYALT = strdup(optarg);
                break;

            default:
                break;
        }
    }

    if (configFilename.empty()) {
        // set default
        isyslog("[vdrweb] Using default config file /etc/vdr/socket.ini");
        configFilename = "/etc/vdr/socket.ini";
    }

    if (!readConfiguration(configFilename.c_str())) {
        exit(-1);
    }

    return true;
}

bool cPluginWeb::Initialize() {
    isyslog("[vdrweb] vdr-plugin-web %s, %s", VERSION, COMMIT_TEXT);

    // Initialize any background activities the plugin shall perform.
    MagickLib::InitializeMagickEx(nullptr, MAGICK_OPT_NO_SIGNAL_HANDER, NULL);

    return true;
}

bool cPluginWeb::Start() {
    // without a setup entry the command line option -f decides
    if (webSetup.deviceScale < 0) {
        webSetup.deviceScale = useOutputDeviceScale ? 1 : 0;
    }

    isyslog("[vdrweb] Start hbbtv url collector");
    hbbtvDeviceStatus = new cHbbtvDeviceStatus();

    isyslog("[vdrweb] Start Thrift Server on %s:%d", vdrIp.c_str(), vdrPort);
    std::thread t1(startServer);
    t1.detach();

    browserClient = new BrowserClient(browserIp, browserPort);
    transcoderClient = std::make_shared<TranscoderClient>(transcoderIp, transcoderPort);
    StartDownloadWatcher();

    regularWorker = std::make_unique<cRegularWorker>();
    regularWorker->Start();

    return true;
}

void cPluginWeb::Stop() {
    // first everything that uses the clients, then the clients
    thriftServer->stop();
    regularWorker->Stop();
    // first the switch worker of the device status, it uses the stream events
    delete hbbtvDeviceStatus;
    hbbtvDeviceStatus = nullptr;

    StreamEventsShutdown();
    StopDownloadWatcher();
    WebOSDPage::ReleaseShm();

    BrowserClient *client = browserClient;
    browserClient = nullptr;
    delete client;
    transcoderClient.reset();

    if (currentTSDir != nullptr) {
        delete currentTSDir;
    }

    if (currentTSFilename != nullptr) {
        delete currentTSFilename;
    }
}

void cPluginWeb::Housekeeping() {
    // Perform any cleanup or other regular tasks.
}

void cPluginWeb::MainThreadHook() {
    runMainThreadJob();
    closeVideoBelowMenu();

    // Perform actions in the context of the main program thread.
    // WARNING: Use with great care - see PLUGINS.html!
    cHbbtvHint::Process();
    SwitchChannelInMainThread();
}

cString cPluginWeb::Active() {
    // Return a message string if shutdown should be postponed
    return nullptr;
}

time_t cPluginWeb::WakeupTime() {
    // Return custom wakeup time for shutdown script
    return 0;
}

static bool OpenDownloadMenu(OSD_COMMAND command) {
    nextOsdCommand = command;
    if (!cRemote::CallPlugin("web")) {
        nextOsdCommand = OPEN;
        return false;
    }
    return true;
}

std::shared_ptr<TranscoderClient> NewTranscoderClient() {
    return std::make_shared<TranscoderClient>(transcoderIp, transcoderPort);
}

std::shared_ptr<BrowserClient> NewBrowserClient() {
    return std::make_shared<BrowserClient>(browserIp, browserPort);
}

void OpenDownloads() {
    OpenDownloadMenu(DOWNLOAD_SELECT);
}

// the list was opened from the page of an application, which keeps running
static bool returnToApplication = false;

void OpenDownloadList() {
    {
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        returnToApplication = page != nullptr && page->getCurrentOsdMode() == OSD;
    }

    OpenDownloadMenu(DOWNLOADS);
}

void ReturnFromDownloads() {
    bool player;
    {
        // another thread may delete the page (releasePlayer)
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        player = page != nullptr && page->getCurrentOsdMode() == PLAYER;
    }

    if (player) {
        OpenDownloadMenu(SHOW_PLAYER_PAGE);
    } else if (returnToApplication) {
        returnToApplication = false;
        OpenDownloadMenu(REOPEN);
    }
}

const char *cPluginWeb::MainMenuEntry() {
    const char *entry = MAINMENUENTRYALT != nullptr ? MAINMENUENTRYALT : MAINMENUENTRY;

    std::string status = DownloadStatus();
    if (status.empty()) {
        return entry;
    }

    mainMenuEntry = cString::sprintf("%s (%s)", entry, status.c_str());
    return mainMenuEntry;
}

cOsdObject *cPluginWeb::DownloadMenu(int command) {
    {
        // another thread may delete the page (releasePlayer)
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        bool player = page != nullptr && page->getCurrentOsdMode() == PLAYER;

        if (command == SHOW_PLAYER_PAGE) {
            if (player) {
                page->Display();
            }
            return nullptr;
        }

        // the page of a video lies above the menu, it gives its OSD free
        if (player) {
            page->HideOsd();
        }
    }

    if (command == DOWNLOADS) {
        return new cMenuWebDownloads();
    }

    // the applications mostly show the broadcasts of the last days
    DownloadLookupType input;
    input.maxHeight = webSetup.DownloadMaxHeight();
    std::string channelId;
    {
        LOCK_CHANNELS_READ
        LOCK_SCHEDULES_READ
        const cChannel *currentChannel = Channels->GetByNumber(cDevice::CurrentChannel());
        if (currentChannel != nullptr) {
            input.channel = currentChannel->Name();
            channelId = *currentChannel->GetChannelID().ToString();

            const cSchedule *schedule = Schedules->GetSchedule(currentChannel);
            time_t now = time(nullptr);
            for (const cEvent *e = schedule != nullptr ? schedule->Events()->First() : nullptr; e != nullptr; e = schedule->Events()->Next(e)) {
                if (e->Title() != nullptr && e->StartTime() >= now - 8 * 24 * 3600 && e->StartTime() <= now) {
                    DownloadEpgEvent event;
                    event.title = e->Title();
                    event.start = e->StartTime();
                    input.epg.push_back(event);
                }
            }
        }
    }

    return new cMenuWebDownloadSelect(input, channelId);
}

// empty: no current channel
static std::string CurrentChannelId() {
    // only a copy: the browser may answer slowly, not with the lock of the channels
    LOCK_CHANNELS_READ
    const cChannel *channel = Channels->GetByNumber(cDevice::CurrentChannel());
    return channel != nullptr ? *channel->GetChannelID().ToString() : "";
}

void StartOwnApplication() {
    std::string channelId = CurrentChannelId();
    if (channelId.empty()) {
        esyslog("[vdrweb] StartOwnApplication: no current channel");
        return;
    }

    // the window of the previous application for the live picture
    if (lastVideoWidth > 0 && lastVideoHeight > 0) {
        lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;
        VideoPlayer::setVideoFullscreen();
    }

    dsyslog("[vdrweb] start the own application");
    browserClient->StartApplication(channelId, "MAIN", "", "", "", "");
}

cOsdObject *cPluginWeb::MainMenuAction() {
    dsyslog("[vdrweb] MainMenuAction: command = %d\n", (int)nextOsdCommand);

    // the application is started, the hint is not needed anymore
    cHbbtvHint::Hide();

    if (nextOsdCommand == DOWNLOADS || nextOsdCommand == DOWNLOAD_SELECT || nextOsdCommand == SHOW_PLAYER_PAGE) {
        OSD_COMMAND command = nextOsdCommand;
        nextOsdCommand = OPEN;
        return DownloadMenu(command);
    }

    if (nextOsdCommand == CLOSE) {
        nextOsdCommand = OPEN;

        // close OSD
        return nullptr;
    }

    std::string channelId = CurrentChannelId();
    if (channelId.empty()) {
        esyslog("[vdrweb] MainMenuAction: no current channel");
        nextOsdCommand = OPEN;
        return nullptr;
    }

    restoreFullscreen();
    videoWindowClosed = false;
    pageHidden = false;

    // resolution and frame rate from the setup, the browser may have been restarted
    if (nextOsdCommand != REOPEN) {
        SendRenderParameters();
    }

    bool startOwnApp = false;
    if (nextOsdCommand == OPEN && !browserClient->RedButton(channelId)) {
        bool available = browserClient->ping();
        if (!available || !webSetup.ownAppFallback) {
            // no OSD: it would only show an empty page, or the application of the last channel
            Skins.QueueMessage(mtInfo, available ? tr("No HbbTV application on this channel") : tr("Browser not available"));
            return nullptr;
        }
        startOwnApp = true;
    }

    // only directly after the start of the application of the channel
    WebOSDPage::SetOwnAppKeyActive(nextOsdCommand == OPEN && !startOwnApp);

    // the application shown again gets its window again, it doesn't send it a second time
    if (nextOsdCommand == REOPEN && closedVideoWindow.Width() > 0 && closedVideoWindow.Height() > 0) {
        lastVideoX = closedVideoWindow.X();
        lastVideoY = closedVideoWindow.Y();
        lastVideoWidth = closedVideoWindow.Width();
        lastVideoHeight = closedVideoWindow.Height();
        VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    }
    closedVideoWindow = cRect::Null;

    WebOSDPage* page = WebOSDPage::Create(useOutputDeviceScale, OSD);

    // OPEN started the application above, REOPEN shows the current page again
    if (startOwnApp) {
        StartOwnApplication();
    } else if (nextOsdCommand == URL) {
        browserClient->StartApplication(channelId, "URL", param_userAgent, param_referrer, param_cookie, param_url);
    } else if (nextOsdCommand == MAIN) {
        browserClient->StartApplication(channelId, "MAIN", param_userAgent, param_referrer, param_cookie, "");
    } else if (nextOsdCommand == M3U) {
        browserClient->StartApplication(channelId, "M3U", param_userAgent, param_referrer, param_cookie, param_m3uContent);
    }

    nextOsdCommand = OPEN;

    return page;
}

cMenuSetupPage *cPluginWeb::SetupMenu() {
    return new cMenuSetupWeb();
}

bool cPluginWeb::SetupParse(const char *Name, const char *Value) {
    if (!strcasecmp(Name, "HbbtvHint")) {
        hbbtvHintSetup.enabled = atoi(Value);
    } else if (!strcasecmp(Name, "HbbtvHintDuration")) {
        hbbtvHintSetup.duration = constrain(atoi(Value), 1, 60);
    } else if (!strcasecmp(Name, "HbbtvHintPosition")) {
        hbbtvHintSetup.position = constrain(atoi(Value), 0, 3);
    } else if (!strcasecmp(Name, "Resolution")) {
        webSetup.resolution = constrain(atoi(Value), 0, 4);
    } else if (!strcasecmp(Name, "DeviceScale")) {
        // overrides the command line option -f
        webSetup.deviceScale = atoi(Value) ? 1 : 0;
        useOutputDeviceScale = webSetup.deviceScale;
    } else if (!strcasecmp(Name, "FrameRate")) {
        webSetup.frameRate = constrain(atoi(Value), 0, 4);
    } else if (!strcasecmp(Name, "Mse")) {
        webSetup.mse = atoi(Value) ? 1 : 0;
    } else if (!strcasecmp(Name, "ZdfQuirks")) {
        webSetup.zdfQuirks = atoi(Value) ? 1 : 0;
    } else if (!strcasecmp(Name, "AutoClose")) {
        int seconds = constrain(atoi(Value), 0, 60);
        webSetup.autoClose = seconds > 0 && seconds < 5 ? 5 : seconds;
    } else if (!strcasecmp(Name, "DownloadRate")) {
        webSetup.downloadRate = constrain(atoi(Value), 0, 1000);
    } else if (!strcasecmp(Name, "DownloadQuality")) {
        webSetup.downloadQuality = constrain(atoi(Value), 0, 2);
    } else if (!strcasecmp(Name, "DownloadReserve")) {
        webSetup.downloadReserve = constrain(atoi(Value), 0, 1000);
    } else if (!strcasecmp(Name, "DownloadParallel")) {
        webSetup.downloadParallel = constrain(atoi(Value), 1, 10);
    } else if (!strcasecmp(Name, "OsdSharedMemory")) {
        webSetup.osdSharedMemory = atoi(Value) != 0;
    } else if (!strcasecmp(Name, "DownloadsKey")) {
        webSetup.downloadsKey = constrain(atoi(Value), 0, 12);
    } else if (!strcasecmp(Name, "OwnAppKey")) {
        webSetup.ownAppKey = constrain(atoi(Value), 0, 11);
    } else if (!strcasecmp(Name, "OwnAppFallback")) {
        webSetup.ownAppFallback = atoi(Value) ? 1 : 0;
    } else if (!strcasecmp(Name, "DownloadRecording")) {
        webSetup.downloadRecording = constrain(atoi(Value), 0, 1);
    } else if (!strcasecmp(Name, "RecordingLifetime")) {
        webSetup.recordingLifetime = constrain(atoi(Value), 0, MAXLIFETIME);
    } else {
        return false;
    }

    return true;
}

bool cPluginWeb::Service(const char *Id, void *Data = nullptr) {
    param_url = "";
    param_m3uContent = "";
    param_userAgent = "";
    param_referrer = "";
    param_cookie = "";

    if (! Data) {
        // There exists no service without data
        return false;
    }

    if (strcmp(Id, "WebApp-Main-v1.0") == 0) {
        WebApp_Main_v1_0 *sc = (WebApp_Main_v1_0*)Data;
        nextOsdCommand = MAIN;
        cRemote::CallPlugin("web");

        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        return true;
    }

    if (strcmp(Id, "WebApp-M3U-v1.0") == 0) {
        WebApp_M3U_v1_0 *sc = (WebApp_M3U_v1_0*)Data;
        nextOsdCommand = M3U;

        param_m3uContent = sc->m3uContent;
        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        cRemote::CallPlugin("web");
        return true;
    }

    if (strcmp(Id, "WebApp-Url-v1.0") == 0) {
        WebApp_Url_v1_0 *sc = (WebApp_Url_v1_0*)Data;
        nextOsdCommand = URL;

        param_url = sc->url;
        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        cRemote::CallPlugin("web");
        return true;
    }

    return false;
}

// SVDRP HIDE: returns after the page and its OSD are gone, then the output device can be
// detached. VDR executes the commands in an own thread, the main thread closes the page.
static bool HidePage() {
    {
        std::lock_guard<std::recursive_mutex> lock(playerMutex);
        if (pageHidden) {
            return true;
        }
        if (videoPlayer == nullptr && !WebOSDPage::IsOpen()) {
            return false;
        }

        pageHidden = true;
        releasePlayer();
        nextOsdCommand = CLOSE;
        if (!cRemote::CallPlugin("web")) {
            nextOsdCommand = OPEN;
            pageHidden = false;
            return false;
        }
    }

    for (int i = 0; i < 60; ++i) {
        {
            std::lock_guard<std::recursive_mutex> lock(playerMutex);
            if (nextOsdCommand != CLOSE && !WebOSDPage::IsOpen()) {
                return true;
            }
        }
        cCondWait::SleepMs(50);
    }

    esyslog("[vdrweb] HIDE: the main thread doesn't close the page");
    return true;
}

// SVDRP SHOW: the page as it was before HIDE
static bool ShowPage() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);
    if (!pageHidden) {
        return false;
    }

    nextOsdCommand = REOPEN;
    if (!cRemote::CallPlugin("web")) {
        nextOsdCommand = OPEN;
        return false;
    }

    // the window of the application for the live picture
    if (lastVideoWidth > 0 && lastVideoHeight > 0) {
        VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    }
    return true;
}

const char **cPluginWeb::SVDRPHelpPages() {
    static const char *HelpPages[] = {
        "DOWNLOADS\n"
        "    Open the list of the downloads.",
        "HIDE\n"
        "    Close the page, the browser keeps the application. Before the output\n"
        "    device is detached.",
        "SHOW\n"
        "    Show the page closed by HIDE again.",
        nullptr
    };
    return HelpPages;
}

cString cPluginWeb::SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) {
    if (strcasecmp(Command, "DOWNLOADS") == 0) {
        if (OpenDownloadMenu(DOWNLOADS)) {
            return "Downloads opened";
        }
        ReplyCode = 550;
        return "Another plugin call is pending";
    }

    if (strcasecmp(Command, "HIDE") == 0) {
        if (HidePage()) {
            return "Page hidden";
        }
        ReplyCode = 550;
        return "No page is open";
    }

    if (strcasecmp(Command, "SHOW") == 0) {
        if (ShowPage()) {
            return "Page shown";
        }
        ReplyCode = 550;
        return "No page is hidden";
    }

    return nullptr;
}

bool cPluginWeb::readConfiguration(const char* configFile) {
    // check at first if configFile really exists
    struct stat path_stat;
    stat(configFile, &path_stat);
    if (!S_ISREG(path_stat.st_mode)) {
        esyslog("[vdrweb] Unable to read config file: %s. Reason: %s", configFile, strerror(errno));
        return false;
    }

    mINI::INIFile file(configFile);
    mINI::INIStructure ini;
    auto result = file.read(ini);

    if (!result) {
        esyslog("[vdrweb] Unable to read config file: %s", configFile);
        return false;
    }

    try {
        browserIp = ini["browser"]["http_ip"];
        if (browserIp.empty()) {
            esyslog("[vdrweb] http ip (browser) not found");
            return false;
        }

        std::string tmpBrowserPort = ini["browser"]["http_port"];
        if (tmpBrowserPort.empty()) {
            esyslog("[vdrweb] http port (browser) not found");
            return false;
        }

        transcoderIp = ini["transcoder"]["http_ip"];
        if (transcoderIp.empty()) {
            esyslog("[vdrweb] http ip (transcoder) not found");
            return false;
        }

        std::string tmpTranscoderPort = ini["transcoder"]["http_port"];
        if (tmpTranscoderPort.empty()) {
            esyslog("[vdrweb] http port (transcoder) not found");
            return false;
        }

        vdrIp = ini["vdr"]["http_ip"];
        if (vdrIp.empty()) {
            esyslog("[vdrweb] http ip (vdr) not found");
            return false;
        }

        std::string tmpVdrPort = ini["vdr"]["http_port"];
        if (tmpVdrPort.empty()) {
            esyslog("[vdrweb] http port (vdr) not found");
            return false;
        }

        browserPort = std::stoi(tmpBrowserPort);
        transcoderPort = std::stoi(tmpTranscoderPort);
        vdrPort = std::stoi(tmpVdrPort);
    } catch (...) {
        esyslog("[vdrweb] configuration error. aborting...");
        return false;
    }

    return true;
}

VDRPLUGINCREATOR(cPluginWeb); // Don't touch this!
