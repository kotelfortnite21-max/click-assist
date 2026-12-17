#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>

using namespace geode::prelude;

static constexpr int maxSimulationStepsPerInput = 1024;
static constexpr int spamCps = 6;
static constexpr int assumedHoldTicks = 24;
static constexpr int longCorrectionTicks = 60;

struct Queued { int wait; bool down; int button; };
struct SimulationResult {
    int frames = 0;
    bool died = false;
    bool unsure = false;
    bool invalid = false;
};

static std::deque<Queued> queue;
// Delay applied to the input that started the queue. Every input that arrives
// while the queue is non-empty gets the same delay, so hold lengths are kept.
static int queueShift = 0;
static Ref<PlayerObject> ghost;
static bool simulating = false, ghostDead = false, ghostUnsure = false;
static bool assisted = false;
static float stepDt = 0.25f;

// Times of the last `spamCps` presses, used as a ring buffer
static std::array<std::chrono::steady_clock::time_point, spamCps> presses;
static int pressCount = 0, nextPress = 0;

static void resetPresses() {
    pressCount = nextPress = 0;
}

static void recordPress() {
    presses[nextPress] = std::chrono::steady_clock::now();
    nextPress = (nextPress + 1) % spamCps;
    pressCount = std::min(pressCount + 1, spamCps);
}

// True if the last `spamCps` presses all happened within one second
static bool isSpamming() {
    return pressCount == spamCps &&
        std::chrono::steady_clock::now() - presses[nextPress] <= std::chrono::seconds(1);
}

static void resetRunState() {
    queue.clear();
    queueShift = 0;
    resetPresses();
    assisted = false;
}

class SimulationScope {
public:
    SimulationScope() { simulating = true; }
    ~SimulationScope() { simulating = false; }
};

static int setting(char const* key) {
    return static_cast<int>(Mod::get()->getSettingValue<int64_t>(key));
}

static bool modeEnabled(PlayerObject* p) {
    if (!p || !Mod::get()->getSettingValue<bool>("enabled")) return false;
    char const* key = "cube";
    if (p->m_isShip) key = "ship";
    else if (p->m_isBall) key = "ball";
    else if (p->m_isBird) key = "ufo";
    else if (p->m_isDart) key = "wave";
    else if (p->m_isRobot) key = "robot";
    else if (p->m_isSpider) key = "spider";
    else if (p->m_isSwing) key = "swing";
    return Mod::get()->getSettingValue<bool>(key);
}

static void syncGhost(PlayerObject* real) {
    ghost->copyAttributes(real);
    ghost->setPosition(real->getPosition());
    ghost->setRotation(real->getRotation());
    ghost->m_yVelocity = real->m_yVelocity;
    ghost->m_playerSpeed = real->m_playerSpeed;
    ghost->m_vehicleSize = real->m_vehicleSize;
    ghost->m_gravityMod = real->m_gravityMod;
    ghost->m_isUpsideDown = real->m_isUpsideDown;
    ghost->m_isOnGround = real->m_isOnGround;
    ghost->m_isShip = real->m_isShip;
    ghost->m_isBird = real->m_isBird;
    ghost->m_isBall = real->m_isBall;
    ghost->m_isDart = real->m_isDart;
    ghost->m_isRobot = real->m_isRobot;
    ghost->m_isSpider = real->m_isSpider;
    ghost->m_isSwing = real->m_isSwing;
}

// One physics tick. False if the ghost died or hit something not simulated
static bool stepGhost(GJBaseGameLayer* layer) {
    if (ghost->m_collisionLogTop) ghost->m_collisionLogTop->removeAllObjects();
    if (ghost->m_collisionLogBottom) ghost->m_collisionLogBottom->removeAllObjects();
    if (ghost->m_collisionLogLeft) ghost->m_collisionLogLeft->removeAllObjects();
    if (ghost->m_collisionLogRight) ghost->m_collisionLogRight->removeAllObjects();
    layer->checkCollisions(ghost, stepDt, false);
    if (ghostDead || ghostUnsure) return false;
    ghost->update(stepDt);
    return true;
}

// Ticks the ghost lasts if the input happens after `delay` ticks
static SimulationResult simulate(
    GJBaseGameLayer* layer, PlayerObject* real, bool down, int delay,
    int horizon, int maxSteps, int& remainingSteps
) {
    if (simulating || !layer || !real || !ghost || ghost == real || remainingSteps <= 0) {
        return {.invalid = true};
    }

    syncGhost(real);
    ghostDead = ghostUnsure = false;
    SimulationScope scope;

    // The ghost is reused between simulations, so its button state may be left
    // over from the last one. Start from what the real player is doing:
    // not holding before a press, holding before a release.
    if (down) ghost->releaseButton(PlayerButton::Jump);
    else ghost->pushButton(PlayerButton::Jump);

    int t = 0;
    for (; t < horizon && t < maxSteps && remainingSteps > 0; t++) {
        remainingSteps--;
        if (t == delay) {
            if (down) ghost->pushButton(PlayerButton::Jump);
            else ghost->releaseButton(PlayerButton::Jump);
        }
        if (down && t == delay + assumedHoldTicks) ghost->releaseButton(PlayerButton::Jump);
        if (!stepGhost(layer)) break;
    }
    // Only out of budget if the run was cut short by the budget itself,
    // not by a death or an unsimulated object on the last allowed step
    bool outOfBudget = remainingSteps == 0 && t < horizon && t < maxSteps &&
        !ghostDead && !ghostUnsure;
    return {
        .frames = t,
        .died = ghostDead,
        .unsure = ghostUnsure,
        .invalid = outOfBudget
    };
}

// Buffer size for this input. At 6+ clicks in the last second:
// Spam toggle off = no buffer, on = buffer capped at "spam-leeway"
static int currentLeeway() {
    int leeway = setting("leeway");
    if (!isSpamming()) return leeway;
    if (!Mod::get()->getSettingValue<bool>("spam")) return 0;
    return std::min(leeway, setting("spam-leeway"));
}

// 0 means: leave the input alone
static int findDelay(GJBaseGameLayer* layer, PlayerObject* real, bool down) {
    if (down) recordPress(); // the ghost's CPS counter
    int leeway = currentLeeway();
    if (leeway <= 0) return 0; // nothing to search, so skip simulating

    int danger = setting("danger");
    int horizon = setting("lookahead");
    // "60 Tick Correction": look 60 ticks ahead and correct deaths up to 60 ticks away
    if (Mod::get()->getSettingValue<bool>("sixty-tick-correction")) {
        danger = longCorrectionTicks;
        horizon = longCorrectionTicks;
    }
    // Enough budget for the first check plus a full-length check of every delay,
    // capped so a huge leeway can't freeze the game on a click
    int remainingSteps = static_cast<int>(std::clamp<long long>(
        (leeway + 1LL) * horizon + danger + 1,
        maxSimulationStepsPerInput, maxSimulationStepsPerInput * 4));
    if (danger < 0 || horizon <= 0) return 0;
    auto now = simulate(layer, real, down, 0, horizon, danger + 1, remainingSteps);
    // Only step in when the input as timed leads to a death soon
    if (now.invalid || now.unsure || !now.died || now.frames > danger) return 0;

    int best = 0, bestTime = now.frames + assumedHoldTicks;
    for (int d = 1; d <= leeway && remainingSteps > 0; d++) {
        auto result = simulate(layer, real, down, d, horizon, horizon, remainingSteps);
        if (result.invalid) break;    // out of budget: keep the best found so far
        if (result.unsure) continue;  // can't judge this delay, try the next one
        if (!result.died && result.frames >= horizon) return d;
        if (result.frames > bestTime) { best = d; bestTime = result.frames; }
        // Died before the input happened: every later delay dies the same way
        if (result.died && result.frames < d) break;
    }
    return best;
}

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this || button != 1 ||
            !isPlayer1 || m_isPlatformer || !ghost) {
            return GJBaseGameLayer::handleButton(down, button, isPlayer1);
        }
        // Keep order and spacing: inputs after a delayed one are delayed
        // by the same amount, so a press-then-release keeps its hold length
        if (!queue.empty()) {
            if (down) recordPress(); // skips the pathfinder, still counts
            queue.push_back({queueShift, down, button});
            return;
        }
        if (modeEnabled(m_player1) && !m_player1->m_isDead) {
            int d = findDelay(this, m_player1, down);
            if (d > 0) {
                assisted = true;
                queueShift = d;
                queue.push_back({d, down, button});
                return;
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (!isHalfTick && !queue.empty()) {
            for (auto& q : queue) q.wait--;
            while (!queue.empty() && queue.front().wait <= 0) {
                auto q = queue.front();
                queue.pop_front();
                GJBaseGameLayer::handleButton(q.down, q.button, true);
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    // Orbs, pads and portals are not simulated: stop, and never activate them
    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (simulating && player == ghost) { ghostUnsure = true; return false; }
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }
};

class $modify(PlayerObject) {
    void update(float dt) {
        if (!simulating) {
            auto pl = PlayLayer::get();
            if (pl && pl->m_player1 == this && dt > 0.f && dt <= 0.3f) stepDt = dt;
        }
        PlayerObject::update(dt);
    }
};

class $modify(PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        resetRunState();
        if (ghost) {
            ghost->removeFromParentAndCleanup(true);
            ghost = nullptr;
        }
        if (!m_objectLayer) return;

        ghost = PlayerObject::create(1, 1, this, m_objectLayer, true);
        if (!ghost) return;
        ghost->setVisible(false);
        m_objectLayer->addChild(ghost);
    }

    void resetLevel() {
        resetRunState();
        PlayLayer::resetLevel();
    }

    void onQuit() {
        resetRunState();
        ghost = nullptr;
        PlayLayer::onQuit();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (simulating && player == ghost) { ghostDead = true; return; }
        if (object == m_anticheatSpike) return PlayLayer::destroyPlayer(player, object);
        bool old = m_isTestMode;
        if (assisted) m_isTestMode = true; // safe mode
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        bool old = m_isTestMode;
        if (assisted) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }
};

class $modify(AssistPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Assist"), this,
            menu_selector(AssistPause::onAssist));
        auto menu = CCMenu::create();
        menu->addChild(button);
        menu->setPosition({50.f, 30.f});
        this->addChild(menu, 10);
    }

    void onAssist(CCObject*) {
        openSettingsPopup(Mod::get());
    }
};
