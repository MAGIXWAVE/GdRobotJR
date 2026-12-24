#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <matjson.hpp>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace geode::prelude;

// --- Win32 Serial Helper ---
class SerialPort {
private:
    HANDLE hSerial = INVALID_HANDLE_VALUE;
    ULONGLONG lastReconnectTickMs = 0;

public:
    bool isConnected() const { return hSerial != INVALID_HANDLE_VALUE; }

    void disconnect() {
        if (hSerial != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            char zero = '0';
            WriteFile(hSerial, &zero, 1, &written, nullptr);
            CloseHandle(hSerial);
            hSerial = INVALID_HANDLE_VALUE;
        }
    }

    bool connect(const std::string& port, DWORD baudRate = CBR_115200) {
        disconnect();
        if (port.empty()) return false;

        std::string fullPort = port.starts_with("\\\\.\\") ? port : "\\\\.\\" + port;
        hSerial = CreateFileA(
            fullPort.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr
        );
        if (hSerial == INVALID_HANDLE_VALUE) return false;

        DCB dcb = {0};
        dcb.DCBlength = sizeof(dcb);
        if (!GetCommState(hSerial, &dcb)) { disconnect(); return false; }

        dcb.BaudRate = baudRate;
        dcb.ByteSize = 8;
        dcb.StopBits = ONESTOPBIT;
        dcb.Parity = NOPARITY;
        dcb.fDtrControl = DTR_CONTROL_DISABLE;

        if (!SetCommState(hSerial, &dcb)) { disconnect(); return false; }
        PurgeComm(hSerial, PURGE_TXCLEAR | PURGE_RXCLEAR);
        return true;
    }

    bool tryReconnectThrottled(const std::string& port, ULONGLONG cooldownMs = 1000) {
        ULONGLONG now = GetTickCount64();
        if (now - lastReconnectTickMs < cooldownMs) return false;
        lastReconnectTickMs = now;
        return connect(port);
    }

    bool sendByte(char data) {
        if (hSerial == INVALID_HANDLE_VALUE) return false;
        DWORD bytesWritten = 0;
        BOOL ok = WriteFile(hSerial, &data, 1, &bytesWritten, nullptr);
        return ok && bytesWritten == 1;
    }

    ~SerialPort() { disconnect(); }
};

struct MacroAction { int frame = 0; bool down = false; };
struct ScheduledEvent { int tick = 0; bool down = false; };

struct ModeProfileTuning {
    int minHoldTicks = 1;
    int minToggleGapTicks = 2;
    int releaseLagTicks = 0;
    bool deferRapidReleases = true;
    bool coalesceMicroTaps = false;
};

static SerialPort g_serial;
static std::vector<MacroAction> g_rawMacro;
static double g_macroFps = 240.0;
static std::vector<ScheduledEvent> g_schedule;
static size_t g_nextEventIdx = 0;
static int g_simTick = 0;

static bool g_expectedDown = false;
static bool g_actualDown = false;
static bool g_lastSentDown = false;
static bool g_hasSentState = false;
static int g_lastTransitionTick = -1000;
static int g_lastPressTick = -1000;
static int g_pendingReleaseTick = -1;
static bool g_hasPendingRelease = false;
static int g_inaccuracies = 0;
static bool g_automationUsedThisRun = false;

// HUD pointers
static cocos2d::CCLayerColor* g_topCard = nullptr;
static cocos2d::CCLayerColor* g_botCard = nullptr;
static cocos2d::CCLabelBMFont* g_inaccuracyLabel = nullptr;
static cocos2d::CCLabelBMFont* g_timingLabel = nullptr;
static cocos2d::CCLabelBMFont* g_macroInputLabel = nullptr;
static cocos2d::CCLabelBMFont* g_realInputLabel = nullptr;
static cocos2d::CCLayerColor* g_flashOverlay = nullptr;

static std::string toLowerCopy(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

static bool isModEnabled() {
    return Mod::get()->getSettingValue<bool>("enabled");
}

static bool isSafeMode() {
    return Mod::get()->getSettingValue<bool>("safe-mode");
}

static bool canAutomateNow() {
    return isModEnabled() && !isSafeMode();
}

static double getEffectiveMacroFps() {
    int preset = static_cast<int>(Mod::get()->getSettingValue<int64_t>("fps-preset"));
    switch (preset) {
        case 1: return 60.0;
        case 2: return 120.0;
        case 3: return 240.0;
        default: return g_macroFps > 0.0 ? g_macroFps : 240.0;
    }
}

static ModeProfileTuning getProfileTuning() {
    int profile = static_cast<int>(Mod::get()->getSettingValue<int64_t>("gamemode-profile"));
    switch (profile) {
        case 1: return {1, 1, 2, false, false}; // ship
        case 2: return {1, 1, 0, false, false}; // wave
        case 3: return {2, 3, 1, true, true};   // swing
        case 4: return {2, 3, 1, true, true};   // spam
        default: return {1, 2, 0, true, false}; // normal
    }
}

static void refreshOverlayVisibility() {
    bool showOverlays = isModEnabled();

    if (g_topCard) g_topCard->setVisible(showOverlays);
    if (g_botCard) g_botCard->setVisible(showOverlays);
    if (g_inaccuracyLabel) g_inaccuracyLabel->setVisible(showOverlays);
    if (g_timingLabel) g_timingLabel->setVisible(showOverlays);
    if (g_macroInputLabel) g_macroInputLabel->setVisible(showOverlays);
    if (g_realInputLabel) g_realInputLabel->setVisible(showOverlays);

    if (!showOverlays && g_flashOverlay) {
        g_flashOverlay->stopAllActions();
        g_flashOverlay->setOpacity(0);
    }
}

static void refreshInaccuracyLabel() {
    if (!g_inaccuracyLabel) return;
    if (!isModEnabled()) {
        g_inaccuracyLabel->setString("Inaccuracies: 0 [OFF]");
        g_inaccuracyLabel->setColor({165, 170, 180});
    } else if (isSafeMode()) {
        g_inaccuracyLabel->setString(fmt::format("Inaccuracies: {} [SAFE LOCK]", g_inaccuracies).c_str());
        g_inaccuracyLabel->setColor({110, 240, 170});
    } else if (g_automationUsedThisRun) {
        g_inaccuracyLabel->setString(fmt::format("Inaccuracies: {} [NO REWARDS]", g_inaccuracies).c_str());
        g_inaccuracyLabel->setColor({255, 195, 95});
    } else {
        g_inaccuracyLabel->setString(fmt::format("Inaccuracies: {}", g_inaccuracies).c_str());
        g_inaccuracyLabel->setColor({255, 255, 255});
    }
}

static void refreshInputViewer() {
    if (g_macroInputLabel) {
        g_macroInputLabel->setString(g_expectedDown ? "Macro: HOLD" : "Macro: OFF");
        g_macroInputLabel->setColor(
            g_expectedDown ? cocos2d::ccColor3B{100, 255, 120} : cocos2d::ccColor3B{165, 170, 180}
        );
    }
    if (g_realInputLabel) {
        g_realInputLabel->setString(g_actualDown ? "Real:  HOLD" : "Real:  OFF");
        g_realInputLabel->setColor(
            g_actualDown ? cocos2d::ccColor3B{100, 255, 120} : cocos2d::ccColor3B{165, 170, 180}
        );
    }
}

static void triggerInaccuracyFlash() {
    if (!g_flashOverlay || !isModEnabled()) return;
    g_flashOverlay->stopAllActions();
    g_flashOverlay->setOpacity(95);
    g_flashOverlay->runAction(cocos2d::CCFadeTo::create(0.22f, 0));
}

static void showTimingMessage(std::string const& msg, cocos2d::ccColor3B color) {
    if (!g_timingLabel || !isModEnabled()) return;
    g_timingLabel->stopAllActions();
    g_timingLabel->setString(msg.c_str());
    g_timingLabel->setColor(color);
    g_timingLabel->setOpacity(255);
    g_timingLabel->runAction(cocos2d::CCSequence::create(
        cocos2d::CCDelayTime::create(0.65f),
        cocos2d::CCFadeTo::create(0.25f, 0),
        nullptr
    ));
}

static void recordInaccuracy(std::string const& reason = "", cocos2d::ccColor3B color = {255, 90, 90}) {
    ++g_inaccuracies;
    refreshInaccuracyLabel();
    triggerInaccuracyFlash();
    if (!reason.empty()) showTimingMessage(reason, color);
}

static bool sendSerialState(bool down) {
    if (g_serial.sendByte(down ? '1' : '0')) return true;
    auto port = Mod::get()->getSettingValue<std::string>("com-port");
    if (g_serial.tryReconnectThrottled(port) && g_serial.sendByte(down ? '1' : '0')) return true;
    return false;
}

static std::string describeTimingError(bool down) {
    int bestDiff = std::numeric_limits<int>::max();
    bool found = false;

    for (auto const& ev : g_schedule) {
        if (ev.down != down) continue;
        int diff = g_simTick - ev.tick;
        if (std::abs(diff) < std::abs(bestDiff)) {
            bestDiff = diff;
            found = true;
        }
    }

    const char* verb = down ? "Press" : "Release";
    if (!found) return fmt::format("{}: EXTRA", verb);
    if (bestDiff < 0) return fmt::format("{} EARLY ({}t)", verb, -bestDiff);
    if (bestDiff > 0) return fmt::format("{} LATE (+{}t)", verb, bestDiff);
    return fmt::format("{} DESYNC", verb);
}

void triggerSolenoidTest() {
    if (isSafeMode()) {
        Notification::create("Safe Mode is ON: turn it off to test solenoid.", NotificationIcon::Warning)->show();
        return;
    }
    auto port = Mod::get()->getSettingValue<std::string>("com-port");
    if (!g_serial.isConnected() && !g_serial.connect(port)) {
        Notification::create(fmt::format("Arduino not connected on {}!", port), NotificationIcon::Error)->show();
        return;
    }
    if (!sendSerialState(true)) {
        Notification::create(fmt::format("Write failed on {} (check COM port/monitor).", port), NotificationIcon::Error)->show();
        return;
    }
    Sleep(35);
    g_serial.sendByte('0');
    Notification::create(fmt::format("Solenoid test pulse sent on {}!", port), NotificationIcon::Success)->show();
}

bool loadMacroFromFile(const asp::fs::Path& path) {
    g_rawMacro.clear();
    g_macroFps = 240.0;
    if (path.empty()) return false;

    std::string ext = toLowerCopy(path.extension().value_or(""));
    if (ext != "json" && ext != ".json") return false;

    auto parsed = utils::file::readJson(path);
    if (!parsed) return false;

    auto root = parsed.unwrap();
    if (root.contains("framerate")) g_macroFps = root["framerate"].asDouble().unwrapOr(240.0);
    else if (root.contains("fps")) g_macroFps = root["fps"].asDouble().unwrapOr(240.0);
    if (g_macroFps <= 0.0) g_macroFps = 240.0;

    matjson::Value const* inputsArr = nullptr;
    if (root.contains("inputs") && root["inputs"].isArray()) inputsArr = &root["inputs"];
    else if (root.contains("events") && root["events"].isArray()) inputsArr = &root["events"];
    else if (root.isArray()) inputsArr = &root;
    if (!inputsArr) return false;

    for (auto const& item : inputsArr->asArray().unwrap()) {
        if (!item.isObject() || !item.contains("frame") || !item.contains("down")) continue;

        int btn = item.contains("btn") ? static_cast<int>(item["btn"].asInt().unwrapOr(1))
            : (item.contains("button") ? static_cast<int>(item["button"].asInt().unwrapOr(1)) : 1);

        bool isP2 = (item.contains("2p") && item["2p"].asBool().unwrapOr(false)) ||
            (item.contains("p2") && item["p2"].asBool().unwrapOr(false)) ||
            (item.contains("player2") && item["player2"].asBool().unwrapOr(false));

        if (btn != 1 || isP2) continue;

        int frame = static_cast<int>(item["frame"].asInt().unwrapOr(-1));
        if (frame < 0) continue;

        g_rawMacro.push_back({frame, item["down"].asBool().unwrapOr(false)});
    }

    std::sort(g_rawMacro.begin(), g_rawMacro.end(), [](auto const& a, auto const& b) {
        return a.frame < b.frame;
    });
    return !g_rawMacro.empty();
}

void rebuildSchedule() {
    g_schedule.clear();
    g_nextEventIdx = 0;
    g_simTick = 0;
    g_expectedDown = false;
    g_actualDown = false;
    g_lastSentDown = false;
    g_hasSentState = false;
    g_lastTransitionTick = -1000;
    g_lastPressTick = -1000;
    g_pendingReleaseTick = -1;
    g_hasPendingRelease = false;
    g_inaccuracies = 0;

    int offset = static_cast<int>(Mod::get()->getSettingValue<int64_t>("tick-offset"));
    ModeProfileTuning tuning = getProfileTuning();
    double fps = getEffectiveMacroFps();
    double scale = 240.0 / fps;

    int lastPressTick = -1;
    bool currentlyDown = false;

    std::vector<ScheduledEvent> temp;
    temp.reserve(g_rawMacro.size());

    for (auto const& action : g_rawMacro) {
        int scaledTick = static_cast<int>(std::llround(action.frame * scale));
        int effectiveOffset = action.down ? offset : std::max(0, offset - tuning.releaseLagTicks);
        int targetTick = std::max(0, scaledTick - effectiveOffset);

        if (action.down) {
            if (currentlyDown && targetTick <= lastPressTick) targetTick = lastPressTick + 1;
            lastPressTick = targetTick;
            currentlyDown = true;
            temp.push_back({targetTick, true});
        } else {
            if (currentlyDown && tuning.minHoldTicks > 0 && targetTick < lastPressTick + tuning.minHoldTicks) {
                targetTick = lastPressTick + tuning.minHoldTicks;
            }
            if (tuning.coalesceMicroTaps && (targetTick - lastPressTick) <= 1) continue;
            currentlyDown = false;
            temp.push_back({targetTick, false});
        }
    }

    std::stable_sort(temp.begin(), temp.end(), [](auto const& a, auto const& b) {
        if (a.tick != b.tick) return a.tick < b.tick;
        return !a.down && b.down;
    });

    g_schedule = std::move(temp);
    refreshInaccuracyLabel();
    refreshInputViewer();
    refreshOverlayVisibility();
}

void resetPlayback() {
    g_simTick = 0;
    g_nextEventIdx = 0;
    g_expectedDown = false;
    g_actualDown = false;
    g_lastSentDown = false;
    g_hasSentState = false;
    g_lastTransitionTick = -1000;
    g_lastPressTick = -1000;
    g_pendingReleaseTick = -1;
    g_hasPendingRelease = false;
    g_inaccuracies = 0;
    g_automationUsedThisRun = false;
    g_serial.sendByte('0');

    refreshInaccuracyLabel();
    refreshInputViewer();
    refreshOverlayVisibility();

    if (g_timingLabel) {
        g_timingLabel->stopAllActions();
        g_timingLabel->setString("");
        g_timingLabel->setOpacity(0);
    }
    if (g_flashOverlay) {
        g_flashOverlay->stopAllActions();
        g_flashOverlay->setOpacity(0);
    }
}

$on_mod(Loaded) {
    auto port = Mod::get()->getSettingValue<std::string>("com-port");
    if (!isSafeMode()) (void)g_serial.connect(port);

    auto macroPath = Mod::get()->getSettingValue<asp::fs::Path>("macro-file");
    if (loadMacroFromFile(macroPath)) rebuildSchedule();

    listenForSettingChanges<std::string>("com-port", [](std::string newPort) {
        if (isSafeMode()) return;
        if (g_serial.connect(newPort)) Notification::create("Connected to " + newPort, NotificationIcon::Success)->show();
        else Notification::create("Failed to open " + newPort, NotificationIcon::Error)->show();
    });

    listenForSettingChanges<asp::fs::Path>("macro-file", [](asp::fs::Path newPath) {
        if (loadMacroFromFile(newPath)) rebuildSchedule();
    });

    listenForSettingChanges<bool>("enabled", [](bool enabled) {
        if (!enabled) g_serial.sendByte('0');
        refreshInaccuracyLabel();
        refreshOverlayVisibility();
    });

    listenForSettingChanges<int64_t>("tick-offset", [](int64_t) { rebuildSchedule(); });
    listenForSettingChanges<int64_t>("fps-preset", [](int64_t) { rebuildSchedule(); });
    listenForSettingChanges<int64_t>("gamemode-profile", [](int64_t) { rebuildSchedule(); });
    listenForSettingChanges<bool>("safe-mode", [](bool safe) {
        if (safe) g_serial.disconnect();
        else (void)g_serial.connect(Mod::get()->getSettingValue<std::string>("com-port"));
        refreshInaccuracyLabel();
    });

    ButtonSettingPressedEventV3(Mod::get(), "test-click").listen([](std::string_view btnID) {
        if (btnID == "pulse") triggerSolenoidTest();
        return ListenerResult::Propagate;
    }).leak();
}

class $modify(MyMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        auto spr = ButtonSprite::create("GD Bot");
        auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { triggerSolenoidTest(); });
        if (auto bottomMenu = this->getChildByID("bottom-menu")) {
            bottomMenu->addChild(btn);
            bottomMenu->updateLayout();
        }
        return true;
    }
};

class $modify(MyPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto spr = ButtonSprite::create("Robot Settings", "goldFont.fnt", "GJ_button_01.png", 0.55f);
        auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) {
            geode::openSettingsPopup(Mod::get());
        });

        if (auto menu = this->getChildByID("right-button-menu")) {
            menu->addChild(btn);
            menu->updateLayout();
            return;
        }
        auto winSize = cocos2d::CCDirector::get()->getWinSize();
        auto fallbackMenu = cocos2d::CCMenu::create();
        fallbackMenu->setID("gd-robot-pause-menu"_spr);
        fallbackMenu->setPosition({winSize.width - 75.f, winSize.height * 0.5f});
        fallbackMenu->addChild(btn);
        this->addChild(fallbackMenu, 20);
    }
};

class $modify(MyKeyboardDispatcher, cocos2d::CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(cocos2d::enumKeyCodes key, bool isKeyDown, bool isKeyRepeat, double timestamp) {
        if (isKeyDown && !isKeyRepeat && key == cocos2d::KEY_F8) triggerSolenoidTest();
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, isKeyDown, isKeyRepeat, timestamp);
    }
};

class $modify(MyPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        rebuildSchedule();
        auto winSize = cocos2d::CCDirector::get()->getWinSize();

        auto flash = cocos2d::CCLayerColor::create({255, 40, 40, 0}, winSize.width, winSize.height);
        flash->setID("gd-robot-flash-overlay"_spr);
        this->addChild(flash, 95);
        g_flashOverlay = flash;

        auto topCard = cocos2d::CCLayerColor::create({12, 16, 24, 155}, 255.f, 48.f);
        topCard->setPosition({10.f, winSize.height - 58.f});
        topCard->setID("gd-robot-top-card"_spr);
        this->addChild(topCard, 98);
        g_topCard = topCard;

        auto inacLabel = cocos2d::CCLabelBMFont::create("Inaccuracies: 0", "bigFont.fnt");
        inacLabel->setScale(0.40f);
        inacLabel->setAnchorPoint({0.f, 1.f});
        inacLabel->setPosition({18.f, winSize.height - 16.f});
        this->addChild(inacLabel, 100);
        g_inaccuracyLabel = inacLabel;

        auto timingLabel = cocos2d::CCLabelBMFont::create("", "bigFont.fnt");
        timingLabel->setScale(0.34f);
        timingLabel->setAnchorPoint({0.f, 1.f});
        timingLabel->setPosition({18.f, winSize.height - 36.f});
        timingLabel->setOpacity(0);
        this->addChild(timingLabel, 100);
        g_timingLabel = timingLabel;

        auto botCard = cocos2d::CCLayerColor::create({12, 16, 24, 155}, 150.f, 44.f);
        botCard->setPosition({10.f, 10.f});
        botCard->setID("gd-robot-bot-card"_spr);
        this->addChild(botCard, 98);
        g_botCard = botCard;

        auto macroLabel = cocos2d::CCLabelBMFont::create("Macro: OFF", "bigFont.fnt");
        macroLabel->setScale(0.34f);
        macroLabel->setAnchorPoint({0.f, 0.f});
        macroLabel->setPosition({18.f, 31.f});
        this->addChild(macroLabel, 100);
        g_macroInputLabel = macroLabel;

        auto realLabel = cocos2d::CCLabelBMFont::create("Real:  OFF", "bigFont.fnt");
        realLabel->setScale(0.34f);
        realLabel->setAnchorPoint({0.f, 0.f});
        realLabel->setPosition({18.f, 15.f});
        this->addChild(realLabel, 100);
        g_realInputLabel = realLabel;

        refreshInaccuracyLabel();
        refreshInputViewer();
        refreshOverlayVisibility();
        return true;
    }

    void levelComplete() {
        if (g_automationUsedThisRun || isModEnabled()) {
            if (m_level) {
                m_level->m_coinsVerified = 0;
                m_level->m_stars = 0;
            }
            Notification::create("Robot output active: coins and stars blocked.", NotificationIcon::Warning)->show();
        }
        PlayLayer::levelComplete();
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        resetPlayback();
    }

    void onQuit() {
        g_topCard = nullptr;
        g_botCard = nullptr;
        g_inaccuracyLabel = nullptr;
        g_timingLabel = nullptr;
        g_macroInputLabel = nullptr;
        g_realInputLabel = nullptr;
        g_flashOverlay = nullptr;
        resetPlayback();
        PlayLayer::onQuit();
    }
};

class $modify(MyGameLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        if (!canAutomateNow()) return;

        g_automationUsedThisRun = true;
        refreshInaccuracyLabel();

        ModeProfileTuning tuning = getProfileTuning();
        bool speedComp = Mod::get()->getSettingValue<bool>("speed-compensation");

        if (g_hasPendingRelease && g_simTick >= g_pendingReleaseTick) {
            g_hasPendingRelease = false;
            if (g_lastSentDown) {
                if (!sendSerialState(false)) {
                    recordInaccuracy("SERIAL FAIL", {255, 80, 80});
                } else {
                    g_lastSentDown = false;
                    g_hasSentState = true;
                    g_lastTransitionTick = g_simTick;
                }
            }
        }

        int speedBias = 0;
        if (speedComp && dt > 0.f) {
            double ratio = (1.0 / 240.0) / static_cast<double>(dt);
            speedBias = static_cast<int>(std::clamp(std::llround((ratio - 1.0) * 2.0), -2LL, 2LL));
        }

        int effectiveTick = g_simTick + speedBias;

        while (g_nextEventIdx < g_schedule.size() && g_schedule[g_nextEventIdx].tick <= effectiveTick) {
            const auto ev = g_schedule[g_nextEventIdx];
            g_expectedDown = ev.down;
            ++g_nextEventIdx;
            refreshInputViewer();

            if (ev.down && g_hasPendingRelease && g_lastSentDown) {
                g_hasPendingRelease = false;
                if (sendSerialState(false)) {
                    g_lastSentDown = false;
                    g_hasSentState = true;
                    g_lastTransitionTick = g_simTick;
                }
            }

            if (g_hasSentState && g_lastSentDown == ev.down) continue;

            if (tuning.deferRapidReleases && !ev.down && g_hasSentState &&
                (g_simTick - g_lastTransitionTick) < tuning.minToggleGapTicks) {
                g_pendingReleaseTick = g_lastTransitionTick + tuning.minToggleGapTicks;
                g_hasPendingRelease = true;
                continue;
            }

            if (ev.down && g_hasSentState && !g_lastSentDown &&
                (g_simTick - g_lastPressTick) < tuning.minToggleGapTicks) {
                continue;
            }

            if (!ev.down) g_hasPendingRelease = false;

            if (!sendSerialState(ev.down)) {
                recordInaccuracy("SERIAL FAIL", {255, 80, 80});
            } else {
                g_lastSentDown = ev.down;
                g_hasSentState = true;
                g_lastTransitionTick = g_simTick;
                if (ev.down) g_lastPressTick = g_simTick;
            }
        }

        if (isLastTick || !isHalfTick) {
            ++g_simTick;
        }
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        GJBaseGameLayer::handleButton(down, button, isPlayer1);

        if (isPlayer1 && button == 1) {
            g_actualDown = down;
            refreshInputViewer();

            if (canAutomateNow() && !g_hasPendingRelease && !g_schedule.empty() && down != g_expectedDown) {
                std::string msg = describeTimingError(down);
                cocos2d::ccColor3B color = msg.find("EARLY") != std::string::npos
                    ? cocos2d::ccColor3B{255, 220, 80}
                    : cocos2d::ccColor3B{255, 95, 95};
                recordInaccuracy(msg, color);
            }
        }
    }
};
