#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <fstream>
#include <set>

using namespace geode::prelude;

static bool noclip() { return Mod::get()->getSettingValue<bool>("noclip"); }
static float speed() { return static_cast<float>(Mod::get()->getSettingValue<double>("speed")); }
static int tps() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("tps")); }
static int fps() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("fps")); }
static bool playing() { return Mod::get()->getSettingValue<bool>("play"); }
static bool recording() { return !playing() && Mod::get()->getSettingValue<bool>("record"); }
static bool cheating() { return noclip() || speed() != 1.f || playing() || recording() || tps() != 240; }

struct Input { int tick; int button; bool down; bool p1; };
static std::vector<Input> macro, pending;
static size_t nextInput = 0;
static bool inTick = false;

static std::string macroPath(GJGameLevel* level) {
    return (Mod::get()->getSaveDir() /
        fmt::format("{}-{}.txt", level->m_levelID.value(), std::string(level->m_levelName))).string();
}

static void saveMacro(GJGameLevel* level) {
    std::ofstream out(macroPath(level));
    for (auto& i : macro) out << i.tick << ' ' << i.button << ' ' << i.down << ' ' << i.p1 << '\n';
}

static void loadMacro(GJGameLevel* level) {
    macro.clear();
    std::ifstream in(macroPath(level));
    Input i;
    while (in >> i.tick >> i.button >> i.down >> i.p1) macro.push_back(i);
}

// Inputs are recorded and replayed at the same point: the start of a physics tick
class $modify(ReplayLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (inTick && playing()) return;
        if (inTick && recording()) {
            pending.push_back({0, button, down, isPlayer1});
            return;
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    // TPS bypass: same stepping as the game, with our tick length instead of 1/240
    double getModifiedDelta(float dt) {
        if (tps() == 240 || static_cast<GJBaseGameLayer*>(PlayLayer::get()) != this) {
            return GJBaseGameLayer::getModifiedDelta(dt);
        }
        if (m_resumeTimer > 0) {
            --m_resumeTimer;
            dt = 0.f;
        }
        double step = std::min(m_gameState.m_timeWarp, 1.f) / static_cast<double>(tps());
        double total = dt + m_extraDelta;
        double result = std::round(total / step) * step;
        m_extraDelta = total - result;
        return result;
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        bool inLevel = static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this;
        if (inLevel && !isHalfTick) {
            int now = m_gameState.m_currentProgress;
            if (recording()) {
                for (auto i : pending) {
                    i.tick = now;
                    macro.push_back(i);
                    GJBaseGameLayer::handleButton(i.down, i.button, i.p1);
                }
                pending.clear();
            }
            if (playing()) {
                while (nextInput < macro.size() && macro[nextInput].tick <= now) {
                    auto& i = macro[nextInput++];
                    GJBaseGameLayer::handleButton(i.down, i.button, i.p1);
                }
            }
        }
        inTick = inLevel;
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        inTick = false;
    }
};

class $modify(HackPlayLayer, PlayLayer) {
    struct Fields { bool used = false; };

    void postUpdate(float dt) {
        if (cheating()) m_fields->used = true;
        PlayLayer::postUpdate(dt);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        m_fields->used = cheating();
        pending.clear();
        nextInput = 0;
        if (playing()) loadMacro(m_level);
        if (recording()) {
            // Drop inputs after the restart point (start or checkpoint)
            int now = m_gameState.m_currentProgress;
            std::erase_if(macro, [now](Input const& i) { return i.tick >= now; });
            std::set<std::pair<int, bool>> held;
            for (auto& i : macro) {
                if (i.down) held.insert({i.button, i.p1});
                else held.erase({i.button, i.p1});
            }
            for (auto& [button, p1] : held) macro.push_back({now, button, false, p1});
        }
    }

    // Safe mode: attempts that used a hack don't save progress
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (noclip() && object != m_anticheatSpike) return;
        bool old = m_isTestMode;
        if (m_fields->used) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (m_fields->used || cheating()) m_isTestMode = true;
        if (recording()) saveMacro(m_level);
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }
};

class $modify(HackScheduler, CCScheduler) {
    void update(float dt) {
        float s = speed();
        if (fps() > 0) {
            auto director = CCDirector::sharedDirector();
            double interval = 1.0 / fps();
            if (std::abs(director->getAnimationInterval() - interval) > 1e-6) {
                director->setAnimationInterval(interval);
            }
        }
        FMOD::ChannelGroup* group = nullptr;
        auto engine = FMODAudioEngine::sharedEngine();
        if (engine->m_system && engine->m_system->getMasterChannelGroup(&group) == FMOD_OK) {
            group->setPitch(s);
        }
        CCScheduler::update(dt * s);
    }
};

class $modify(HackPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Hack"), this, menu_selector(HackPauseLayer::onHack)
        );
        auto menu = CCMenu::create();
        menu->addChild(button);
        menu->setPosition({ 100.f, CCDirector::sharedDirector()->getWinSize().height - 30.f });
        this->addChild(menu, 100);
    }

    void onHack(CCObject*) {
        openSettingsPopup(Mod::get());
    }
};
