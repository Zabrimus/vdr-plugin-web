#pragma once

#include <iostream>
#include <mutex>

#include <thrift/protocol/TBinaryProtocol.h>
#include <thrift/transport/TSocket.h>
#include <thrift/transport/TTransportUtils.h>

#include "VdrPluginWeb.h"

using namespace apache::thrift;
using namespace apache::thrift::protocol;
using namespace apache::thrift::transport;
using namespace ::pluginweb;

extern bool vdrClientLogThriftMessages;

class VdrClient {
public:
    VdrClient(std::string vdrIp, int vdrPort);
    ~VdrClient();

    bool ping();

    bool ProcessOsdUpdate(int disp_width, int disp_height, int x, int y, int width, int height, std::string& data);
    bool ProcessOsdUpdateQoi(int disp_width, int disp_height, int x, int y, const std::string& imageQoi);
    bool ProcessTSPacket(std::string& packets);
    bool ProcessOsdFrame(int render_width, int render_height, bool qoi, const std::vector<OsdRectType>& rects);

    bool StartVideo(std::string& videoInfo, bool mse = false);
    bool StopVideo();
    bool Pause();
    bool Resume();
    bool ResetVideo(std::string& videoInfo, bool mse = false);
    bool Seeked();

    bool VideoSize(int x, int y, int w, int h);
    bool VideoFullscreen();

    bool SelectAudioTrack(std::string& nr);
    bool SelectSubtitleTrack(const std::string& nr);
    bool EndOfStream();
    bool StreamEventFilter(int componentTag, bool enable);

    bool SwitchChannel(const std::string& channelId, int onid, int tsid, int sid, int direction = 0);

    bool OsdEmpty(bool empty);
    bool ProcessOsdShm(int render_width, int render_height, const std::string& name, const std::vector<OsdRectType>& rects);

    bool IsWebActive();

private:
    bool connect();
    void reset();
    template <typename F> bool processInternal(F &&request);

private:
    VdrPluginWebClient *client;
    std::shared_ptr<TSocket> socket;
    std::shared_ptr<TTransport> transport;
    std::recursive_mutex vdr_send_mutex;
};