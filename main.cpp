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
static float rawSpeed() { return static_cast<float>(Mod::get()->getSettingValue<double>("speed")); }
// Each hack reports the game's normal value while its box is unchecked
static float speed() { return flag("speed-on") ? rawSpeed() : 1.f; }
static int tps() { return flag("tps-on") ? static_cast<int>(Mod::get()->getSettingValue<int64_t>("tps")) : 240; }
static int fps() { return flag("fps-on") ? static_cast<int>(Mod::get()->getSettingValue<int64_t>("fps")) : 0; }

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
static std::string macroLevel;
static bool g_unsaved = false;
static int g_tab = 0;
static size_t nextInput = 0;
static bool injecting = false;
static bool resetting = false;
static bool stepRequested = false;
static bool normalCBS = false; // the game's own click settings for this level
static bool normalCOS = false;

static bool cheating() {
    return flag("hitboxes") || flag("layout") || flag("noclip") || flag("stepper") || speed() != 1.f || tps() != 240 || g_mode != Mode::Off;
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

static std::string levelKey(GJGameLevel* level) {
    return fmt::format("{}-{}", level->m_levelID.value(), std::string(level->m_levelName));
}

static void note(std::string const& text, bool good) {
    Notification::create(text, good ? NotificationIcon::Success : NotificationIcon::Error)->show();
}

static bool hasMacro(GJGameLevel* level) {
    return !macro.empty() && macroLevel == levelKey(level);
}

// Saving only happens when the Save button is pressed
static void saveMacro(GJGameLevel* level) {
    std::ofstream out(macroPath(level));
    writeInputs(out);
    out.close();
    if (!out) return note("Could not save the macro", false);
    g_unsaved = false;
    note(fmt::format("Saved to slot {}", slot()), true);
}

static void loadMacro(GJGameLevel* level) {
    std::ifstream in(macroPath(level));
    readInputs(in);
    macroLevel = levelKey(level);
    g_unsaved = false;
}

// ---------- menu ----------
class HackPopup : public Popup {
protected:
    PauseLayer* m_pause = nullptr;
    CCLabelBMFont* m_info = nullptr;
    CCLabelBMFont* m_slot = nullptr;
    CCLabelBMFont* m_speedText = nullptr;
    std::vector<CCNode*> m_pages[3];
    int m_page = -1; // -1 means visible on every tab
    bool m_discard = false;

    void track(CCNode* node) {
        if (m_page >= 0) m_pages[m_page].push_back(node);
    }

    CCLabelBMFont* label(std::string const& text, float x, float y, float scale) {
        auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        l->setScale(scale);
        l->setPosition({ x, y });
        m_mainLayer->addChild(l);
        track(l);
        return l;
    }

    void button(char const* text, float x, float y, float scale, std::function<void()> action) {
        auto sprite = ButtonSprite::create(text, "bigFont.fnt", "GJ_button_05.png", .8f);
        sprite->setScale(scale);
        auto item = CCMenuItemExt::createSpriteExtra(sprite, [action](CCMenuItemSpriteExtra*) { action(); });
        item->setPosition({ x, y });
        m_buttonMenu->addChild(item);
        track(item);
    }

    void toggle(char const* name, char const* key, float x, float y) {
        std::string setting = key;
        auto item = CCMenuItemExt::createTogglerWithStandardSprites(.6f, [setting](CCMenuItemToggler* t) {
            Mod::get()->setSettingValue<bool>(setting, !t->isToggled());
        });
        item->toggle(flag(key));
        item->setPosition({ x, y });
        m_buttonMenu->addChild(item);
        track(item);
        label(name, x + 18.f, y, .4f)->setAnchorPoint({ 0.f, .5f });
    }

    // Type any number; it is capped at 900000
    void numberBox(char const* name, char const* key, int low, float y) {
        auto input = TextInput::create(130.f, "0");
        input->setCommonFilter(CommonFilter::Uint);
        input->setString(fmt::format("{}", Mod::get()->getSettingValue<int64_t>(key)));
        input->setScale(.75f);
        input->setPosition({ 220.f, y });
        std::string setting = key;
        input->setCallback([setting, low](std::string const& text) {
            int value = geode::utils::numFromString<int>(text).unwrapOr(-1);
            if (value >= low) Mod::get()->setSettingValue<int64_t>(setting, std::min(value, 900000));
        });
        m_mainLayer->addChild(input);
        track(input);
    }

    GJGameLevel* level() { return PlayLayer::get()->m_level; }

    void onSpeed(CCObject* sender) {
        float value = .1f + static_cast<SliderThumb*>(sender)->getValue() * 2.9f;
        double rounded = std::round(value * 10) / 10.0;
        Mod::get()->setSettingValue<double>("speed", rounded);
        m_speedText->setString(fmt::format("{:.1f}x", rounded).c_str());
    }

    void refresh() {
        std::string state = g_mode == Mode::Record ? "Recording" : g_mode == Mode::Play ? "Playing" : "Idle";
        size_t count = hasMacro(level()) ? macro.size() : 0;
        auto info = fmt::format("{} | Inputs: {}{}", state, count, count && g_unsaved ? " | Not saved" : "");
        m_info->setString(info.c_str());
        bool used = std::ifstream(macroPath(level())).good();
        m_slot->setString(fmt::format("Slot {} ({})", slot(), used ? "saved" : "empty").c_str());
    }

    void showTab(int tab) {
        g_tab = tab;
        for (int i = 0; i < 3; i++) {
            for (auto node : m_pages[i]) node->setVisible(i == tab);
        }
    }

    void startReplay(Mode mode) {
        if (g_mode == mode) { // the button reads Stop
            g_mode = Mode::Off;
            return this->onClose(nullptr);
        }
        if (mode == Mode::Play) {
            if (!hasMacro(level())) loadMacro(level());
            if (macro.empty()) return note("No macro to play", false);
        } else {
            if (g_unsaved && !macro.empty() && !m_discard) {
                m_discard = true;
                return note("Not saved! Tap Record again to discard", false);
            }
            macro.clear();
            macroLevel = levelKey(level());
            g_unsaved = false;
        }
        g_mode = mode;
        // Copy first: closing destroys this popup
        auto pause = m_pause;
        this->onClose(nullptr);
        auto play = PlayLayer::get();
        if (mode == Mode::Play && play->m_isPracticeMode) play->togglePracticeMode(false);
        pause->onRestartFull(nullptr);
    }

    void exportMacro() {
        if (!hasMacro(level())) loadMacro(level());
        if (macro.empty()) return note("No macro to export", false);
        std::ostringstream out;
        writeInputs(out);
        geode::utils::clipboard::write(out.str());
        note("Macro copied to clipboard", true);
    }

    void importMacro() {
        auto backup = macro;
        std::istringstream in(geode::utils::clipboard::read());
        readInputs(in);
        if (macro.empty()) {
            macro = backup;
            return note("No macro in clipboard", false);
        }
        g_mode = Mode::Off;
        macroLevel = levelKey(level());
        g_unsaved = true;
        note("Imported. Tap Save to keep it", true);
        refresh();
    }

    bool init(PauseLayer* pause) {
        if (!Popup::init(380.f, 260.f)) return false;
        m_pause = pause;
        ccColor3B const cyan = { 0, 230, 255 };
        auto panel = CCLayerColor::create({ 8, 12, 28, 235 }, 368.f, 248.f);
        panel->setPosition({ 6.f, 6.f });
        m_mainLayer->addChild(panel);
        auto line = CCLayerColor::create({ 0, 230, 255, 160 }, 340.f, 1.f);
        line->setPosition({ 20.f, 193.f });
        m_mainLayer->addChild(line);
        label("MINI HACK", 190.f, 240.f, .55f)->setColor(cyan);
        button("Macro", 95.f, 212.f, .6f, [this] { showTab(0); });
        button("Hacks", 190.f, 212.f, .6f, [this] { showTab(1); });
        button("Visual", 285.f, 212.f, .6f, [this] { showTab(2); });

        m_page = 0;
        button(g_mode == Mode::Record ? "Stop" : "Record", 130.f, 170.f, .85f, [this] { startReplay(Mode::Record); });
        button(g_mode == Mode::Play ? "Stop" : "Play", 250.f, 170.f, .85f, [this] { startReplay(Mode::Play); });
        m_info = label("", 190.f, 135.f, .35f);
        m_slot = label("", 190.f, 102.f, .4f);
        auto pick = [this](int d) {
            Mod::get()->setSavedValue<int64_t>("slot", std::clamp(slot() + d, 1, 5));
            // An unsaved macro stays in memory so it can be saved to the new slot
            if (!g_unsaved) macro.clear();
            if (g_mode == Mode::Play) g_mode = Mode::Off;
            refresh();
        };
        button("<", 80.f, 102.f, .55f, [pick] { pick(-1); });
        button(">", 300.f, 102.f, .55f, [pick] { pick(1); });
        button("Save", 65.f, 50.f, .6f, [this] {
            if (!hasMacro(level())) return note("Nothing to save", false);
            saveMacro(level());
            refresh();
        });
        button("Load", 140.f, 50.f, .6f, [this] {
            loadMacro(level());
            g_mode = Mode::Off;
            note(macro.empty() ? "This slot is empty" : "Macro loaded", !macro.empty());
            refresh();
        });
        button("Export", 225.f, 50.f, .6f, [this] { exportMacro(); });
        button("Import", 315.f, 50.f, .6f, [this] { importMacro(); });

        m_page = 1;
        toggle("Noclip", "noclip", 45.f, 180.f);
        toggle("Frame stepper", "stepper", 205.f, 180.f);
        toggle("Extrapolation", "extrapolate", 45.f, 150.f);
        toggle("Safe mode", "safe-mode", 205.f, 150.f);
        toggle("Speed", "speed-on", 30.f, 115.f);
        toggle("FPS", "fps-on", 30.f, 75.f);
        toggle("TPS", "tps-on", 30.f, 35.f);
        m_speedText = label(fmt::format("{:.1f}x", rawSpeed()), 320.f, 115.f, .45f);
        auto slider = Slider::create(this, menu_selector(HackPopup::onSpeed), .7f);
        slider->setValue((rawSpeed() - .1f) / 2.9f); // the bar runs from 0.1x to 3x
        slider->setPosition({ 205.f, 115.f });
        m_mainLayer->addChild(slider);
        track(slider);
        numberBox("FPS", "fps", 0, 75.f);
        numberBox("TPS", "tps", 60, 35.f);

        m_page = 2;
        toggle("Show hitboxes", "hitboxes", 40.f, 170.f);
        toggle("Show layout (reopen level)", "layout", 40.f, 138.f);
        toggle("Click between steps", "cbs", 40.f, 100.f);
        toggle("Click on steps", "cos", 40.f, 68.f);
        label("Unticked click boxes keep your game setting", 190.f, 32.f, .28f)->setColor(cyan);

        refresh();
        showTab(g_tab);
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
                g_unsaved = true;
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
        // Click on steps wins if both are ticked
        m_clickOnSteps = flag("cos") || (!flag("cbs") && normalCOS);
        m_clickBetweenSteps = !flag("cos") && (flag("cbs") || normalCBS);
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
        bool hitboxes = false;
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
        // Stop first, so the restart does not wipe the recording
        if (!practiceMode && g_mode == Mode::Record) g_mode = Mode::Off;
        PlayLayer::togglePracticeMode(practiceMode);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        normalCBS = m_clickBetweenSteps;
        normalCOS = m_clickOnSteps;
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
        if (!m_debugDrawNode) return;
        if (flag("hitboxes")) {
            m_isDebugDrawEnabled = true;
            m_debugDrawNode->setVisible(true);
            this->updateDebugDraw();
            m_fields->hitboxes = true;
        } else if (m_fields->hitboxes) {
            m_isDebugDrawEnabled = false;
            m_debugDrawNode->setVisible(false);
            m_fields->hitboxes = false;
        }
    }

    // Layout mode: hide decoration as the level loads
    void addObject(GameObject* object) {
        PlayLayer::addObject(object);
        if (flag("layout") && object && object->m_objectType == GameObjectType::Decoration) {
            object->m_isHide = true;
        }
    }

    void resetLevel() {
        resetting = true;
        PlayLayer::resetLevel();
        resetting = false;
        m_fields->used = cheating();
        nextInput = 0;
        int now = m_gameState.m_currentProgress;
        if (g_mode == Mode::Play) {
            if (!hasMacro(m_level)) g_mode = Mode::Off;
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
        // A death means the playback has drifted, so stop the macro
        if (g_mode == Mode::Play && object != m_anticheatSpike) {
            g_mode = Mode::Off;
            note("Macro stopped: the player died", false);
        }
        bool old = m_isTestMode;
        if (flag("safe-mode") && m_fields->used) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (flag("safe-mode") && (m_fields->used || cheating())) m_isTestMode = true;
        if (g_mode == Mode::Record) {
            g_mode = Mode::Off;
            note("Finished. Open Hack and tap Save", true);
        }
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        g_mode = Mode::Off;
        PlayLayer::onQuit();
    }
};

class $modify(HackScheduler, CCScheduler) {
    void update(float dt) {
        float s = speed();
        auto director = CCDirector::sharedDirector();
        static double normalInterval = 0; // saved while the FPS bypass is on
        if (fps() > 0) {
            if (normalInterval == 0) normalInterval = director->getAnimationInterval();
            double interval = 1.0 / fps();
            if (std::abs(director->getAnimationInterval() - interval) > 1e-9) {
                director->setAnimationInterval(interval);
            }
        } else if (normalInterval != 0) {
            director->setAnimationInterval(normalInterval);
            normalInterval = 0;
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
