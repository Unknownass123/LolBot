#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/TextInput.hpp>
#include <sstream>
#include <fstream>
#include <set>
#include <map>
#include <array>

using namespace geode::prelude;

static bool flag(char const* key) { return Mod::get()->getSettingValue<bool>(key); }
static float speed() { return static_cast<float>(Mod::get()->getSettingValue<double>("speed")); }
static int tps() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("tps")); }
static int fps() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("fps")); }

// ---------- replay ----------
enum class Mode { Off, Record, Play };
struct Input { int tick; int button; bool down; bool p1; float x; float y; double vy; };

// Player state that practice checkpoints don't restore exactly
struct PlayerState { CCPoint pos; float rot = 0; double vy = 0, vx = 0; bool ground = false; };

static PlayerState capture(PlayerObject* p) {
    return { p->getPosition(), p->getRotation(), p->m_yVelocity, p->m_platformerXVelocity, p->m_isOnGround };
}

static void restore(PlayerObject* p, PlayerState const& s) {
    p->setPosition(s.pos);
    p->setRotation(s.rot);
    p->m_yVelocity = s.vy;
    p->m_platformerXVelocity = s.vx;
    p->m_isOnGround = s.ground;
}

static Mode g_mode = Mode::Off;
static std::vector<Input> macro;
static std::string macroKey;
static size_t nextInput = 0;
static bool injecting = false;
static bool resetting = false;
static bool stepRequested = false;

static bool cheating() {
    return flag("noclip") || flag("stepper") || speed() != 1.f || tps() != 240 || g_mode != Mode::Off;
}

static int slot() { return static_cast<int>(Mod::get()->getSavedValue<int64_t>("slot", 1)); }

// Slot 1 keeps the old file name, so earlier replays still load
static std::string macroPath(GJGameLevel* level) {
    std::string suffix = slot() == 1 ? "" : fmt::format("-slot{}", slot());
    return (Mod::get()->getSaveDir() /
        fmt::format("{}-{}{}.mhr", level->m_levelID.value(), std::string(level->m_levelName), suffix)).string();
}

static void writeInputs(std::ostream& out) {
    out.precision(17);
    for (auto& i : macro) {
        out << i.tick << ' ' << i.button << ' ' << i.down << ' ' << i.p1 << ' '
            << i.x << ' ' << i.y << ' ' << i.vy << '\n';
    }
}

static void readInputs(std::istream& in) {
    macro.clear();
    Input i;
    while (in >> i.tick >> i.button >> i.down >> i.p1 >> i.x >> i.y >> i.vy) macro.push_back(i);
}

static void saveMacro(GJGameLevel* level) {
    if (macro.empty()) return;
    std::ofstream out(macroPath(level));
    writeInputs(out);
    Notification::create(fmt::format("Replay saved to slot {}", slot()), NotificationIcon::Success)->show();
}

static void loadMacro(GJGameLevel* level) {
    macroKey = macroPath(level);
    std::ifstream in(macroKey);
    readInputs(in);
}

// ---------- menu ----------
static ccColor3B const CYAN = { 0, 230, 255 };

class HackPopup : public Popup {
protected:
    PauseLayer* m_pause = nullptr;
    CCLabelBMFont* m_status = nullptr;

    CCLabelBMFont* label(std::string const& text, float x, float y, float scale) {
        auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        l->setScale(scale);
        l->setPosition({ x, y });
        m_mainLayer->addChild(l, 1);
        return l;
    }

    void line(float x, float y, float width, float height) {
        auto bar = CCLayerColor::create({ 0, 230, 255, 140 }, width, height);
        bar->setPosition({ x, y });
        m_mainLayer->addChild(bar, 1);
    }

    void button(char const* text, float x, float y, float scale, std::function<void()> action) {
        auto sprite = ButtonSprite::create(text, "bigFont.fnt", "GJ_button_05.png", .8f);
        sprite->setScale(scale);
        auto item = CCMenuItemExt::createSpriteExtra(sprite, [action](CCMenuItemSpriteExtra*) { action(); });
        item->setPosition({ x, y });
        m_buttonMenu->addChild(item);
    }

    void toggle(char const* name, char const* key, float x, float y) {
        std::string setting = key;
        auto item = CCMenuItemExt::createTogglerWithStandardSprites(.6f, [setting](CCMenuItemToggler* t) {
            Mod::get()->setSettingValue<bool>(setting, !t->isToggled());
        });
        item->toggle(flag(key));
        item->setPosition({ x, y });
        m_buttonMenu->addChild(item);
        auto text = label(name, x + 16.f, y, .4f);
        text->setAnchorPoint({ 0.f, .5f });
    }

    // Type any number; it is capped at 900000
    void numberBox(char const* name, char const* key, int low, float y) {
        label(name, 18.f, y, .45f)->setAnchorPoint({ 0.f, .5f });
        auto input = TextInput::create(130.f, "0");
        input->setCommonFilter(CommonFilter::Uint);
        input->setString(fmt::format("{}", Mod::get()->getSettingValue<int64_t>(key)));
        input->setScale(.75f);
        input->setPosition({ 145.f, y });
        std::string setting = key;
        input->setCallback([setting, low](std::string const& text) {
            int value = geode::utils::numFromString<int>(text).unwrapOr(-1);
            if (value >= low) Mod::get()->setSettingValue<int64_t>(setting, std::min(value, 900000));
        });
        m_mainLayer->addChild(input, 1);
    }

    std::string status() {
        if (g_mode == Mode::Record) return "Replay: recording";
        if (g_mode == Mode::Play) return "Replay: playing";
        return "Replay: off";
    }

    std::string slotText() {
        bool used = std::ifstream(macroPath(PlayLayer::get()->m_level)).good();
        return fmt::format("{} {}", slot(), used ? "saved" : "empty");
    }

    void changeSlot(int d) {
        // Save the current recording to its own slot before switching
        if (g_mode == Mode::Record) saveMacro(PlayLayer::get()->m_level);
        g_mode = Mode::Off;
        Mod::get()->setSavedValue<int64_t>("slot", std::clamp(slot() + d, 1, 5));
        if (m_status) m_status->setString(status().c_str());
    }

    void exportMacro() {
        if (g_mode != Mode::Record) loadMacro(PlayLayer::get()->m_level);
        if (macro.empty()) {
            Notification::create("This slot is empty", NotificationIcon::Error)->show();
            return;
        }
        std::ostringstream out;
        writeInputs(out);
        geode::utils::clipboard::write(out.str());
        Notification::create("Macro copied to clipboard", NotificationIcon::Success)->show();
    }

    void importMacro() {
        std::istringstream in(geode::utils::clipboard::read());
        g_mode = Mode::Off;
        m_status->setString(status().c_str());
        readInputs(in);
        if (macro.empty()) {
            Notification::create("No macro in clipboard", NotificationIcon::Error)->show();
            return;
        }
        macroKey = macroPath(PlayLayer::get()->m_level);
        saveMacro(PlayLayer::get()->m_level);
    }

    void startReplay(Mode mode) {
        auto level = PlayLayer::get()->m_level;
        if (mode == Mode::Play) {
            if (g_mode == Mode::Record) saveMacro(level);
            if (macro.empty() || macroKey != macroPath(level)) loadMacro(level);
            if (macro.empty()) {
                Notification::create("This slot is empty for this level", NotificationIcon::Error)->show();
                return;
            }
        } else {
            macro.clear();
            macroKey = macroPath(level);
        }
        g_mode = mode;
        // Copy first: closing destroys this popup
        auto pause = m_pause;
        this->onClose(nullptr);
        auto play = PlayLayer::get();
        if (mode == Mode::Play && play->m_isPracticeMode) play->togglePracticeMode(false);
        pause->onRestartFull(nullptr);
    }

    bool init(PauseLayer* pause) {
        if (!Popup::init(440.f, 290.f)) return false;
        m_pause = pause;
        auto panel = CCLayerColor::create({ 8, 12, 28, 235 }, 428.f, 278.f);
        panel->setPosition({ 6.f, 6.f });
        m_mainLayer->addChild(panel);

        label("MINI HACK", 220.f, 268.f, .6f)->setColor(CYAN);
        line(20.f, 252.f, 400.f, 1.f);
        line(228.f, 20.f, 1.f, 222.f);

        toggle("Noclip", "noclip", 30.f, 232.f);
        toggle("Frame stepper", "stepper", 30.f, 205.f);
        toggle("Extrapolation", "extrapolate", 30.f, 178.f);

        label("Speed", 18.f, 135.f, .45f)->setAnchorPoint({ 0.f, .5f });
        auto shown = label(fmt::format("{:.1f}x", speed()), 150.f, 135.f, .45f);
        auto change = [shown](int d) {
            int tenths = std::clamp(static_cast<int>(std::round(speed() * 10)) + d, 1, 30);
            Mod::get()->setSettingValue<double>("speed", tenths / 10.0);
            shown->setString(fmt::format("{:.1f}x", tenths / 10.0).c_str());
        };
        button("-", 105.f, 135.f, .55f, [change] { change(-1); });
        button("+", 200.f, 135.f, .55f, [change] { change(1); });
        numberBox("FPS", "fps", 0, 90.f);
        numberBox("TPS", "tps", 60, 45.f);

        label("REPLAY", 332.f, 232.f, .5f)->setColor(CYAN);
        auto slotLabel = label("Slot " + slotText(), 332.f, 200.f, .35f);
        auto pick = [this, slotLabel](int d) {
            changeSlot(d);
            slotLabel->setString(("Slot " + slotText()).c_str());
        };
        button("<", 255.f, 200.f, .55f, [pick] { pick(-1); });
        button(">", 410.f, 200.f, .55f, [pick] { pick(1); });

        button("Record", 265.f, 155.f, .5f, [this] { startReplay(Mode::Record); });
        button("Play", 340.f, 155.f, .5f, [this] { startReplay(Mode::Play); });
        button("Stop", 400.f, 155.f, .5f, [this] {
            if (g_mode == Mode::Record) saveMacro(PlayLayer::get()->m_level);
            g_mode = Mode::Off;
            m_status->setString(status().c_str());
        });
        button("Save", 265.f, 110.f, .5f, [this] {
            if (macro.empty()) {
                Notification::create("Nothing to save", NotificationIcon::Error)->show();
                return;
            }
            saveMacro(PlayLayer::get()->m_level);
        });
        button("Export", 335.f, 110.f, .5f, [this] { exportMacro(); });
        button("Import", 400.f, 110.f, .5f, [this] { importMacro(); });

        m_status = label(status(), 332.f, 60.f, .4f);
        m_status->setColor(CYAN);
        return true;
    }

public:
    static HackPopup* create(PauseLayer* pause) {
        auto popup = new HackPopup();
        if (popup->init(pause)) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ---------- game hooks ----------
class $modify(HackBase, GJBaseGameLayer) {
    struct Fields { CCPoint p1, p2, layer, v1, v2, vl; bool shifted = false; };

    bool inLevel() { return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this; }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!injecting && inLevel()) {
            if (g_mode == Mode::Play) return;
            auto player = isPlayer1 ? m_player1 : m_player2;
            if (g_mode == Mode::Record && !resetting && player) {
                auto pos = player->getPosition();
                macro.push_back({ static_cast<int>(m_gameState.m_currentProgress), button, down, isPlayer1,
                    pos.x, pos.y, player->m_yVelocity });
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (g_mode != Mode::Play || !inLevel()) return;
        int now = m_gameState.m_currentProgress;
        while (nextInput < macro.size() && macro[nextInput].tick <= now) {
            auto i = macro[nextInput++];
            auto player = i.p1 ? m_player1 : m_player2;
            // Correct drift only if the player is visibly off the recorded spot
            if (player && ccpDistance(player->getPosition(), { i.x, i.y }) > .5f) {
                player->setPosition({ i.x, i.y });
                player->m_yVelocity = i.vy;
            }
            injecting = true;
            GJBaseGameLayer::handleButton(i.down, i.button, i.p1);
            injecting = false;
        }
    }

    double getModifiedDelta(float dt) {
        if (tps() == 240 || !inLevel()) return GJBaseGameLayer::getModifiedDelta(dt);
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

    // Visual only: moves sprites, never the physics state
    void shiftVisuals(CCPoint const& a, CCPoint const& b, CCPoint const& c) {
        m_player1->CCSprite::setPosition(a);
        m_player2->CCSprite::setPosition(b);
        m_objectLayer->CCNode::setPosition(c);
    }

    void update(float dt) {
        if (!inLevel() || !m_player1 || !m_player2 || !m_objectLayer) {
            GJBaseGameLayer::update(dt);
            return;
        }
        auto f = m_fields.self();
        if (f->shifted) {
            shiftVisuals(f->p1, f->p2, f->layer);
            f->shifted = false;
        }
        if (flag("stepper")) {
            if (!stepRequested) return;
            stepRequested = false;
            m_extraDelta = 0;
            GJBaseGameLayer::update(1.f / tps());
            return;
        }
        // At huge TPS, slow the game down instead of freezing it
        if (tps() > 240) dt = std::min(dt, 2000.f / tps());
        auto before1 = m_player1->CCNode::getPosition();
        auto before2 = m_player2->CCNode::getPosition();
        auto beforeLayer = m_objectLayer->CCNode::getPosition();
        int start = m_gameState.m_currentProgress;
        GJBaseGameLayer::update(dt);
        if (!flag("extrapolate") || g_mode == Mode::Record) return;

        f->p1 = m_player1->CCNode::getPosition();
        f->p2 = m_player2->CCNode::getPosition();
        f->layer = m_objectLayer->CCNode::getPosition();
        int ticks = static_cast<int>(m_gameState.m_currentProgress) - start;
        if (ticks > 0) {
            f->v1 = (f->p1 - before1) * (1.f / ticks);
            f->v2 = (f->p2 - before2) * (1.f / ticks);
            f->vl = (f->layer - beforeLayer) * (1.f / ticks);
        }
        // Skip teleports and respawns
        if (std::hypot(f->v1.x, f->v1.y) > 20.f || std::hypot(f->vl.x, f->vl.y) > 20.f) return;
        float part = std::clamp(static_cast<float>(m_extraDelta * tps()), -.5f, .5f);
        shiftVisuals(f->p1 + f->v1 * part, f->p2 + f->v2 * part, f->layer + f->vl * part);
        f->shifted = true;
    }
};

class $modify(HackPlayLayer, PlayLayer) {
    struct Fields {
        bool used = false;
        std::map<CheckpointObject*, std::array<PlayerState, 2>> saves;
    };

    // Practice fix: remember the exact player state at each checkpoint while recording
    void storeCheckpoint(CheckpointObject* checkpoint) {
        if (g_mode == Mode::Record && m_player1 && m_player2) {
            m_fields->saves[checkpoint] = { capture(m_player1), capture(m_player2) };
        }
        PlayLayer::storeCheckpoint(checkpoint);
    }

    void loadFromCheckpoint(CheckpointObject* checkpoint) {
        PlayLayer::loadFromCheckpoint(checkpoint);
        if (g_mode != Mode::Record) return;
        auto saved = m_fields->saves.find(checkpoint);
        if (saved == m_fields->saves.end()) return;
        restore(m_player1, saved->second[0]);
        restore(m_player2, saved->second[1]);
    }

    // Leaving practice restarts the level, so keep what was recorded first
    void togglePracticeMode(bool practiceMode) {
        if (!practiceMode && g_mode == Mode::Record) {
            saveMacro(m_level);
            g_mode = Mode::Off;
        }
        PlayLayer::togglePracticeMode(practiceMode);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        if (!m_uiLayer) return;
        auto button = CCMenuItemExt::createSpriteExtra(ButtonSprite::create("Step"),
            [](CCMenuItemSpriteExtra*) { stepRequested = true; });
        auto menu = CCMenu::create();
        menu->addChild(button);
        menu->setPosition({ CCDirector::sharedDirector()->getWinSize().width - 50.f, 70.f });
        menu->setVisible(flag("stepper"));
        m_uiLayer->addChild(menu, 100, 7301);
    }

    void postUpdate(float dt) {
        if (cheating()) m_fields->used = true;
        PlayLayer::postUpdate(dt);
    }

    void resetLevel() {
        resetting = true;
        PlayLayer::resetLevel();
        resetting = false;
        m_fields->used = cheating();
        nextInput = 0;
        int now = m_gameState.m_currentProgress;
        if (g_mode == Mode::Play) {
            if (macroKey != macroPath(m_level)) loadMacro(m_level);
            while (now > 0 && nextInput < macro.size() && macro[nextInput].tick <= now) ++nextInput;
        }
        if (g_mode == Mode::Record) {
            // Keep only the inputs before the checkpoint we respawned at
            std::erase_if(macro, [now](Input const& i) { return now == 0 || i.tick > now; });
            std::set<std::pair<int, bool>> held;
            for (auto& i : macro) {
                if (i.down) held.insert({ i.button, i.p1 });
                else held.erase({ i.button, i.p1 });
            }
            for (auto& [button, p1] : held) {
                auto player = p1 ? m_player1 : m_player2;
                auto pos = player->getPosition();
                macro.push_back({ now, button, false, p1, pos.x, pos.y, player->m_yVelocity });
            }
        }
    }

    // Safe mode: attempts that used a hack don't save progress
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (flag("noclip") && object != m_anticheatSpike) return;
        bool old = m_isTestMode;
        if (m_fields->used) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (m_fields->used || cheating()) m_isTestMode = true;
        if (g_mode == Mode::Record) {
            saveMacro(m_level);
            g_mode = Mode::Off;
        }
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        g_mode = Mode::Off;
        macro.clear();
        macroKey.clear();
        PlayLayer::onQuit();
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
        auto level = PlayLayer::get();
        if (level && level->m_uiLayer) {
            if (auto menu = level->m_uiLayer->getChildByTag(7301)) menu->setVisible(flag("stepper"));
        }
        FMOD::ChannelGroup* group = nullptr;
        auto engine = FMODAudioEngine::sharedEngine();
        if (engine->m_system && engine->m_system->getMasterChannelGroup(&group) == FMOD_OK) {
            group->setPitch(s);
            // Silence the music while frame stepping
            static bool wasFrozen = false;
            bool frozen = level && !level->m_isPaused && flag("stepper");
            if (frozen != wasFrozen) group->setPaused(frozen);
            wasFrozen = frozen;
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
        if (auto popup = HackPopup::create(this)) popup->show();
    }
};
