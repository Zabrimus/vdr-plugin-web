#pragma once

#include <atomic>
#include <vdr/osd.h>
#include "webosdpage.h"

extern WebOSDPage *playerWebOsdPage;

// counts the started videos (StartVideo)
extern std::atomic<unsigned> videoGeneration;

class cDummyOsdObject : public cOsdObject {
private:
    unsigned generation;

public:
    cDummyOsdObject() : generation(videoGeneration) {}

    // The user has closed the video (Menu key, osEnd): end its page. VDR also deletes
    // this object before it calls the plugin for the next video. The page then belongs
    // to that video, and its thread may still be using it.
    ~cDummyOsdObject() override {
        if (generation != videoGeneration) {
            return;
        }

        // only a launched page: VDR would keep a pointer to a page deleted otherwise
        cMutexLock controlLock;
        cControl *control = cControl::Control(controlLock, true);
        if (control != nullptr && control == playerWebOsdPage) {
            cControl::Shutdown();
        }
    }

    void Show() override {};
    eOSState ProcessKey(eKeys Key) override {
        auto osd = WebOSDPage::Get();
        if (osd != nullptr) {
            return osd->ProcessKey(Key);
        } else {
            return osContinue;
        }
    }
};
