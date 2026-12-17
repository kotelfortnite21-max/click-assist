#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>

using namespace geode::prelude;

// Run before other mods (noclip, Click Between Frames...), so a ghost death is
// caught here and never reaches them.
static constexpr int32_t hookFirst = -1000000;

static constexpr int maxSimulationStepsPerInput = 1024;
static constexpr int spamCps = 6;
static constexpr int assumedHoldTicks = 24;
static constexpr int longCorrectionTicks = 60;
// Ground modes: in the air this long after the input, then on the ground
// for a few ticks, counts as a safe landing
static constexpr int landAirTicks = 6;
static constexpr int landGroundTicks = 2;
static constexpr int spiderGroundTicks = 12;

struct Queued { int wait; bool down; int button; };
struct SimulationResult {
    int frames = 0;
    bool died = false;
    bool unsure = false;
    bool invalid = false;
    bool landed = false;
};

static std::deque<Queued> queue;
// Delay applied to the input that started the queue. Every input that arrives
// while the queue is non-empty gets the same delay, so hold lengths are kept.
static int queueShift = 0;
static Ref<PlayerObject> ghost;
// The ghost lives in a layer that is never added to the scene: its particles
// and trails are never drawn or updated, and never land in the real level.
static Ref<CCLayer> ghostLayer;
static bool simulating = false, ghostDead = false, ghostUnsure = false, ghostHolding = false;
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

static bool isFlying(PlayerObject* p) {
    return p->m_isShip || p->m_isBird || p->m_isDart || p->m_isSwing;
}

// Letting go only changes anything in these modes
static bool releaseMatters(PlayerObject* p) {
    return p->m_isShip || p->m_isDart || p->m_isRobot || p->m_isDashing;
}

static constexpr uint64_t typeBit(GameObjectType type) {
    return 1ull << static_cast<int>(type);
}

static bool hasType(uint64_t mask, GameObject* object) {
    auto type = static_cast<unsigned>(object->m_objectType);
    return type < 64 && ((mask >> type) & 1);
}

// Touching these changes the player's motion: the ghost can't follow them
static constexpr uint64_t motionTypes =
    typeBit(GameObjectType::YellowJumpPad) | typeBit(GameObjectType::PinkJumpPad) |
    typeBit(GameObjectType::RedJumpPad) | typeBit(GameObjectType::GravityPad) |
    typeBit(GameObjectType::SpiderPad) |
    typeBit(GameObjectType::InverseGravityPortal) | typeBit(GameObjectType::NormalGravityPortal) |
    typeBit(GameObjectType::GravityTogglePortal) |
    typeBit(GameObjectType::ShipPortal) | typeBit(GameObjectType::CubePortal) |
    typeBit(GameObjectType::BallPortal) | typeBit(GameObjectType::UfoPortal) |
    typeBit(GameObjectType::WavePortal) | typeBit(GameObjectType::RobotPortal) |
    typeBit(GameObjectType::SpiderPortal) | typeBit(GameObjectType::SwingPortal) |
    typeBit(GameObjectType::DualPortal) | typeBit(GameObjectType::SoloPortal) |
    typeBit(GameObjectType::TeleportPortal) |
    typeBit(GameObjectType::RegularSizePortal) | typeBit(GameObjectType::MiniSizePortal);

// Orbs only do something when clicked
static constexpr uint64_t orbTypes =
    typeBit(GameObjectType::YellowJumpRing) | typeBit(GameObjectType::PinkJumpRing) |
    typeBit(GameObjectType::RedJumpRing) | typeBit(GameObjectType::GravityRing) |
    typeBit(GameObjectType::GreenRing) | typeBit(GameObjectType::DropRing) |
    typeBit(GameObjectType::CustomRing) | typeBit(GameObjectType::DashRing) |
    typeBit(GameObjectType::GravityDashRing) | typeBit(GameObjectType::SpiderOrb) |
    typeBit(GameObjectType::TeleportOrb);

static bool isSpeedPortal(GameObject* object) {
    switch (object->m_objectID) {
        case 200: case 201: case 202: case 203: case 1334: return true;
        default: return false;
    }
}

static void ghostButton(bool down) {
    ghostHolding = down;
    if (down) ghost->pushButton(PlayerButton::Jump);
    else ghost->releaseButton(PlayerButton::Jump);
}

// Everything the physics step reads. Copying only position and velocity
// (as before) left the ghost with old button, jump-buffer and slope state,
// so its predictions didn't match the real player.
static void syncGhost(PlayerObject* real) {
    ghost->setVisible(false);
    ghost->copyAttributes(real);
    ghost->setScale(real->getScale());
    ghost->setPosition(real->getPosition());
    ghost->setRotation(real->getRotation());
    ghost->m_position = real->m_position;
    ghost->m_lastPosition = real->m_lastPosition;
    ghost->m_yVelocity = real->m_yVelocity;
    ghost->m_fallSpeed = real->m_fallSpeed;
    ghost->m_playerSpeed = real->m_playerSpeed;
    ghost->m_speedMultiplier = real->m_speedMultiplier;
    ghost->m_gravity = real->m_gravity;
    ghost->m_gravityMod = real->m_gravityMod;
    ghost->m_yStart = real->m_yStart;
    ghost->m_vehicleSize = real->m_vehicleSize;
    ghost->m_isUpsideDown = real->m_isUpsideDown;
    ghost->m_isOnGround = real->m_isOnGround;
    ghost->m_isGoingLeft = real->m_isGoingLeft;
    ghost->m_isSideways = real->m_isSideways;
    ghost->m_isDashing = real->m_isDashing;
    ghost->m_isShip = real->m_isShip;
    ghost->m_isBird = real->m_isBird;
    ghost->m_isBall = real->m_isBall;
    ghost->m_isDart = real->m_isDart;
    ghost->m_isRobot = real->m_isRobot;
    ghost->m_isSpider = real->m_isSpider;
    ghost->m_isSwing = real->m_isSwing;
    // button and jump-buffer state
    ghost->m_holdingButtons = real->m_holdingButtons;
    ghost->m_jumpBuffered = real->m_jumpBuffered;
    ghost->m_stateRingJump = real->m_stateRingJump;
    ghost->m_touchedRing = real->m_touchedRing;
    ghost->m_touchedPad = real->m_touchedPad;
    // slopes and what it's standing on
    ghost->m_isOnSlope = real->m_isOnSlope;
    ghost->m_wasOnSlope = real->m_wasOnSlope;
    ghost->m_currentSlope = real->m_currentSlope;
    ghost->m_lastGroundObject = real->m_lastGroundObject;
    ghost->m_collidedObject = real->m_collidedObject;
    ghost->m_lastLandTime = real->m_lastLandTime;
    ghost->m_lastJumpTime = real->m_lastJumpTime;
    ghost->m_totalTime = real->m_totalTime;

    auto it = real->m_holdingButtons.find(static_cast<int>(PlayerButton::Jump));
    ghostHolding = it != real->m_holdingButtons.end() && it->second;
}

// One physics tick, in the game's order: move, then collide.
// False if the ghost died or hit something it can't simulate.
static bool stepGhost(GJBaseGameLayer* layer) {
    ghost->update(stepDt);
    ghost->updateRotation(stepDt);
    if (ghostDead || ghostUnsure) return false;
    if (ghost->m_collisionLogTop) ghost->m_collisionLogTop->removeAllObjects();
    if (ghost->m_collisionLogBottom) ghost->m_collisionLogBottom->removeAllObjects();
    if (ghost->m_collisionLogLeft) ghost->m_collisionLogLeft->removeAllObjects();
    if (ghost->m_collisionLogRight) ghost->m_collisionLogRight->removeAllObjects();
    layer->checkCollisions(ghost, stepDt, false);
    return !ghostDead && !ghostUnsure;
}

// Ticks the ghost lasts if the input happens after `delay` ticks.
// In ground modes a press counts as safe once the jump has landed: before,
// a press only counted as safe if one tap survived the whole look-ahead
// (2 seconds by default), which almost never happens, so nothing got fixed.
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

    bool groundRule = down && !isFlying(real);
    bool spider = real->m_isSpider;
    int airTicks = 0, groundTicks = 0;
    bool landed = false;

    int t = 0;
    for (; t < horizon && t < maxSteps && remainingSteps > 0; t++) {
        remainingSteps--;
        if (t == delay) ghostButton(down);
        if (down && t == delay + assumedHoldTicks) ghostButton(false);
        if (!stepGhost(layer)) break;
        if (!groundRule || t < delay) continue;
        if (!ghost->m_isOnGround) {
            airTicks++;
            groundTicks = 0;
            continue;
        }
        groundTicks++;
        if (spider ? groundTicks >= spiderGroundTicks
                   : airTicks >= landAirTicks && groundTicks > landGroundTicks) {
            landed = true;
            break;
        }
    }
    ghost->stopAllActions();
    if (ghostLayer) {
        // effects the ghost left behind (trails, circles) are removed
        auto* kids = ghostLayer->getChildren();
        while (kids && kids->count() > 1) {
            auto* node = static_cast<CCNode*>(kids->lastObject());
            if (node == ghost) break;
            ghostLayer->removeChild(node, true);
        }
    }
    if (landed) return {.frames = horizon, .landed = true};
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
    if (!down && !releaseMatters(real)) return 0;
    int leeway = currentLeeway();
    if (leeway <= 0) return 0; // nothing to search, so skip simulating

    int danger = setting("danger");
    int horizon = setting("lookahead");
    // "60 Tick Correction": look 60 ticks ahead and correct deaths up to 60 ticks away
    if (Mod::get()->getSettingValue<bool>("sixty-tick-correction")) {
        danger = longCorrectionTicks;
        horizon = longCorrectionTicks;
    }
    if (danger < 0 || horizon <= 0) return 0;
    // Enough budget for the first check plus a full-length check of every delay,
    // capped so a huge leeway can't freeze the game on a click
    int remainingSteps = static_cast<int>(std::clamp<long long>(
        (leeway + 1LL) * horizon + danger + 1,
        maxSimulationStepsPerInput, maxSimulationStepsPerInput * 4));
    auto now = simulate(layer, real, down, 0, horizon, danger + 1, remainingSteps);
    // Only step in when the input as timed leads to a death soon
    if (now.invalid || now.unsure || now.landed || !now.died || now.frames > danger) return 0;

    int best = 0, bestTime = now.frames + assumedHoldTicks;
    for (int d = 1; d <= leeway && remainingSteps > 0; d++) {
        auto result = simulate(layer, real, down, d, horizon, horizon, remainingSteps);
        if (result.invalid) break;    // out of budget: keep the best found so far
        if (result.unsure) continue;  // can't judge this delay, try the next one
        if (result.landed || (!result.died && result.frames >= horizon)) return d;
        if (result.frames > bestTime) { best = d; bestTime = result.frames; }
        // Died before the input happened: every later delay dies the same way
        if (result.died && result.frames < d) break;
    }
    return best;
}

class $modify(GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", hookFirst);
    }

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

    // The ghost never activates anything. Before, touching ANY trigger, coin or
    // other effect object stopped the prediction as "unsure", so most clicks
    // were never corrected. Now only things that change its motion do.
    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (simulating && player == ghost) {
            if (object && (hasType(motionTypes, object) || isSpeedPortal(object) ||
                           (ghostHolding && hasType(orbTypes, object)))) {
                ghostUnsure = true;
            }
            return false;
        }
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
    static void onModify(auto& self) {
        // First in line, so noclip and other mods never see the ghost die.
        // (With noclip, the ghost's deaths were counted as yours: noclip
        // accuracy / death limits then killed you for spikes you never touched.)
        (void)self.setHookPriority("PlayLayer::destroyPlayer", hookFirst);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        resetRunState();
        if (ghost) {
            ghost->removeFromParentAndCleanup(true);
            ghost = nullptr;
        }
        if (!ghostLayer) ghostLayer = CCLayer::create();

        ghost = PlayerObject::create(1, 1, this, ghostLayer, true);
        if (!ghost) return;
        ghost->setVisible(false);
        ghostLayer->addChild(ghost);
    }

    void resetLevel() {
        resetRunState();
        PlayLayer::resetLevel();
    }

    void onQuit() {
        resetRunState();
        if (ghost) ghost->removeFromParentAndCleanup(true);
        ghost = nullptr;
        if (ghostLayer) ghostLayer->removeAllChildrenWithCleanup(true);
        PlayLayer::onQuit();
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (player && player == ghost) {
            // a ghost death never reaches the game or other mods
            if (simulating) ghostDead = true;
            return;
        }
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

        CCNode* sprite = CCSprite::create("assist-button.png"_spr);
        if (sprite) sprite->setScale(0.45f);
        else sprite = ButtonSprite::create("Assist"); // icon missing: text button
        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(AssistPause::onAssist));
        auto menu = CCMenu::create();
        menu->addChild(button);
        menu->setPosition({50.f, 30.f});
        this->addChild(menu, 10);
    }

    void onAssist(CCObject*) {
        openSettingsPopup(Mod::get());
    }
};
