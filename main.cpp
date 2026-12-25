#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>

using namespace geode::prelude;

namespace FrameView {
    // This is a nominal 240 Hz simulation-time counter, not a hardware
    // display-refresh counter. It is useful telemetry for the first milestone.
    static double tickRemainder = 0.0;
    static uint64_t ticks240 = 0;
    static uint64_t jumpPresses = 0;
    static uint64_t jumpReleases = 0;
    static uint64_t lastInputTick = 0;
    static uint64_t lastGap = 0;
    static bool hasPreviousInput = false;
    static CCLabelTTF* hud = nullptr;

    static void reset() {
        tickRemainder = 0.0;
        ticks240 = 0;
        jumpPresses = 0;
        jumpReleases = 0;
        lastInputTick = 0;
        lastGap = 0;
        hasPreviousInput = false;
    }

    static void recordInput(bool pressed) {
        if (pressed) {
            ++jumpPresses;
        } else {
            ++jumpReleases;
        }

        if (hasPreviousInput) {
            lastGap = ticks240 - lastInputTick;
        } else {
            lastGap = 0;
            hasPreviousInput = true;
        }
        lastInputTick = ticks240;
    }

    static void ensureHUD(PlayLayer* layer) {
        if (!layer || hud) return;

        auto winSize = CCDirector::sharedDirector()->getWinSize();
        hud = CCLabelTTF::create("", "Arial", 12.0f);
        if (!hud) return;

        hud->setAnchorPoint({0.f, 1.f});
        hud->setPosition({8.f, winSize.height - 8.f});
        hud->setHorizontalAlignment(kCCTextAlignmentLeft);
        hud->setColor({255, 255, 255});
        hud->setOpacity(230);
        layer->addChild(hud, 9999);
    }

    static void updateHUD(PlayLayer* layer) {
        ensureHUD(layer);
        if (!hud) return;

        auto text = fmt::format(
            "FRAMEVIEW  |  INPUT TELEMETRY\n"
            "240Hz sim ticks: {}\n"
            "Jump presses: {}   releases: {}\n"
            "Ticks since previous input: {}\n"
            "NOTE: input gap != verified frame window",
            ticks240, jumpPresses, jumpReleases, lastGap
        );
        hud->setString(text.c_str());
    }

    static void advanceTime(float dt) {
        if (dt <= 0.f || dt > 0.25f) return;
        tickRemainder += static_cast<double>(dt) * 240.0;
        auto wholeTicks = static_cast<uint64_t>(tickRemainder);
        if (wholeTicks > 0) {
            ticks240 += wholeTicks;
            tickRemainder -= static_cast<double>(wholeTicks);
        }
    }
}

class $modify(FrameViewPlayLayer, PlayLayer) {
    void update(float dt) {
        PlayLayer::update(dt);
        FrameView::advanceTime(dt);
        FrameView::updateHUD(this);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        FrameView::reset();
        if (FrameView::hud) {
            FrameView::hud->setString("FRAMEVIEW  |  waiting for input...");
        }
    }

    void onExit() {
        FrameView::hud = nullptr;
        PlayLayer::onExit();
    }
};

class $modify(FrameViewPlayerObject, PlayerObject) {
    bool pushButton(PlayerButton button) {
        bool result = PlayerObject::pushButton(button);
        if (button == PlayerButton::Jump && PlayLayer::get()) {
            FrameView::recordInput(true);
        }
        return result;
    }

    bool releaseButton(PlayerButton button) {
        bool result = PlayerObject::releaseButton(button);
        if (button == PlayerButton::Jump && PlayLayer::get()) {
            FrameView::recordInput(false);
        }
        return result;
    }
};
