// [Scaffold] by Goolamboi[me] - for Minecraft 1.26.71 (arm64)
#include <pl/Logger.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>

#include "Scanner.hpp"
#include "Signatures.hpp"

namespace {
struct Vec2 { float pitch, yaw; };
struct Vec3 { float x, y, z; };
struct BlockPos { int x, y, z; };

// From BedrockTools 1.5.18
constexpr std::size_t kDimension = 0x1E0, kStateVector = 0x230, kRotation = 0x240;
constexpr std::size_t kBlockSource = 208, kStackCount = 0x22, kStackValid = 0x23;
// Inferred from class layout, NOT confirmed: check these first if nothing is placed
constexpr std::size_t kStackBlock = 0x18, kGameModePlayer = 0x8;

constexpr float kEyeHeight = 1.62f, kLookDownPitch = 80.0f;

using TickFn = void (*)(void *);
using CarriedFn = void *(*)(void *);
using GetBlockFn = const void *(*)(void *, const BlockPos &);
using UseItemOnFn = std::uint32_t (*)(void *, void *, const BlockPos *, std::uint8_t,
                                      const Vec3 *, std::uint32_t, const void *, bool);

using TurnFn = void (*)(void *, Vec2 *);
TurnFn applyTurn;

TickFn tickOriginal;
UseItemOnFn gameUseOriginal, survivalUseOriginal;
CarriedFn getCarried;
GetBlockFn getBlock;

// Settings from the mod menu
std::atomic<bool> lockY{false}, skipCheck{false};
std::atomic<bool> moduleOn{false}, showShortcut{true}, shortcutOn{false};
std::atomic<int> placeDelay{0};
// 0 Normal (at the block), 1 Down, 2 Backward, 3 None
std::atomic<int> headMode{0};
std::atomic<float> turnSpeed{90.0f}, extend{0.5f};

// Learned from the player's first manual block placement
std::atomic<void *> localPlayer{nullptr};
std::atomic<void *> gameMode{nullptr};
UseItemOnFn useItemOn;
std::uint32_t interaction;
bool hitIsRelative;

// Game thread only
bool active, placing;
int levelY;
Vec3 lastPos, aim;
bool hasAim;
float backYaw;

template <class T> T &field(const void *obj, std::size_t offset) {
    return *reinterpret_cast<T *>(reinterpret_cast<std::uintptr_t>(obj) + offset);
}

void learn(UseItemOnFn fn, void *gm, const BlockPos *pos, const Vec3 *hit,
           std::uint32_t mode) {
    void *player = localPlayer.load();
    // Ignore the built-in server's own GameMode in local worlds
    if (placing || !player || !gm || !pos || !hit ||
        field<void *>(gm, kGameModePlayer) != player) return;
    auto rel = [](float v) { return v > -0.01f && v < 1.01f; };
    hitIsRelative = rel(hit->x) && rel(hit->y) && rel(hit->z);
    interaction = mode;
    useItemOn = fn;
    gameMode = gm;
}

std::uint32_t gameUseHook(void *gm, void *item, const BlockPos *pos, std::uint8_t face,
                          const Vec3 *hit, std::uint32_t mode, const void *block, bool first) {
    learn(gameUseOriginal, gm, pos, hit, mode);
    return gameUseOriginal(gm, item, pos, face, hit, mode, block, first);
}

std::uint32_t survivalUseHook(void *gm, void *item, const BlockPos *pos, std::uint8_t face,
                              const Vec3 *hit, std::uint32_t mode, const void *block, bool first) {
    // Set the flag so a nested GameMode call does not replace the outer function
    const bool outer = !placing;
    if (outer) learn(survivalUseOriginal, gm, pos, hit, mode);
    placing = true;
    const auto result = survivalUseOriginal(gm, item, pos, face, hit, mode, block, first);
    if (outer) placing = false;
    return result;
}

bool tryPlace(void *region, const void *air, void *stack, const BlockPos &target) {
    if (getBlock(region, target) != air) return false;
    // {neighbour offset, face of that neighbour that touches the target}
    static constexpr int sides[5][4] = {
        {0, -1, 0, 1}, {-1, 0, 0, 5}, {1, 0, 0, 4}, {0, 0, -1, 3}, {0, 0, 1, 2}};
    for (const auto &s : sides) {
        const BlockPos support{target.x + s[0], target.y + s[1], target.z + s[2]};
        const void *block = getBlock(region, support);
        if (block == air) continue;
        const float base = 0.5f;
        Vec3 hit{base - 0.5f * s[0], base - 0.5f * s[1], base - 0.5f * s[2]};
        if (!hitIsRelative) {
            hit.x += support.x; hit.y += support.y; hit.z += support.z;
        }
        placing = true;
        useItemOn(gameMode.load(), stack, &support, static_cast<std::uint8_t>(s[3]),
                  &hit, interaction, block, true);
        placing = false;
        aim = Vec3{support.x + 0.5f - 0.5f * s[0], support.y + 0.5f - 0.5f * s[1],
                   support.z + 0.5f - 0.5f * s[2]};
        hasAim = true;
        return true;
    }
    return false;
}

float wrap(float degrees) { return std::remainder(degrees, 360.0f); }

// Steers the view through the game's turn function. Which delta axis and sign
// work is found by watching whether each angle gets closer to its goal.
void steer(void *player, const Vec2 *rot, float goalPitch, float goalYaw, bool useYaw) {
    static int mode, pitchCount, yawCount;
    static float pitchError, yawError, yawSign = 1.0f;
    const float maxStep = turnSpeed.load() / 5.0f;
    auto amountFor = [maxStep](float error) { return std::clamp(error * 0.3f, -maxStep, maxStep); };
    float values[2]{};
    const int pitchAxis = mode < 2 ? 1 : 0;

    const float dp = goalPitch - rot->pitch;
    if (std::fabs(dp) < 2.0f) {
        pitchCount = 0;
    } else {
        if (pitchCount == 0) pitchError = std::fabs(dp);
        if (++pitchCount > 10) {
            if (std::fabs(dp) > pitchError - 1.0f) mode = (mode + 1) % 4;
            pitchCount = 0;
        }
        values[pitchAxis] = (mode & 1) ? -amountFor(dp) : amountFor(dp);
    }

    const float dyaw = wrap(goalYaw - rot->yaw);
    if (!useYaw || std::fabs(dyaw) < 3.0f) {
        yawCount = 0;
    } else {
        if (yawCount == 0) yawError = std::fabs(dyaw);
        if (++yawCount > 10) {
            if (std::fabs(dyaw) > yawError + 1.0f) yawSign = -yawSign;
            yawCount = 0;
        }
        values[1 - pitchAxis] = yawSign * amountFor(dyaw);
    }

    if (values[0] == 0.0f && values[1] == 0.0f) return;
    Vec2 delta{values[0], values[1]};
    applyTurn(player, &delta);
}

void turnHead(void *player, const Vec2 *rot, const Vec3 &eye, const BlockPos &below) {
    const int mode = headMode;
    if (mode == 3) return;
    if (mode == 1) return steer(player, rot, kLookDownPitch, 0.0f, false);
    if (mode == 2) return steer(player, rot, kLookDownPitch, backYaw, true);
    // Normal: the face last clicked, or the spot under the feet before that
    const Vec3 point = hasAim ? aim : Vec3{below.x + 0.5f, below.y + 0.5f, below.z + 0.5f};
    const float dx = point.x - eye.x, dy = point.y - eye.y, dz = point.z - eye.z;
    const float flat = std::sqrt(dx * dx + dz * dz);
    constexpr float kDegrees = 57.29578f;
    steer(player, rot, std::atan2(-dy, flat) * kDegrees,
          std::atan2(-dx, dz) * kDegrees, flat > 0.2f);
}

void scaffold(void *player) {
    if (localPlayer.exchange(player) != player) { // new world or respawn
        gameMode = nullptr;
        active = false;
    }
    auto *state = field<void *>(player, kStateVector);
    auto *rot = field<Vec2 *>(player, kRotation);
    void *dimension = field<void *>(player, kDimension);
    if (!state || !rot || !dimension) return;
    void *region = field<void *>(dimension, kBlockSource);
    void *stack = getCarried(player);
    const bool enabled = moduleOn && (!showShortcut || shortcutOn);
    if (!enabled || !region || !stack ||
        !field<std::uint8_t>(stack, kStackValid) || !field<std::uint8_t>(stack, kStackCount) ||
        (!skipCheck && !field<void *>(stack, kStackBlock))) {
        active = false;
        return;
    }

    const Vec3 pos = field<Vec3>(state, 0);
    const int footY = static_cast<int>(std::floor(pos.y - kEyeHeight - 0.2f));
    if (!active) {
        levelY = footY;
        lastPos = pos;
        hasAim = false;
        backYaw = wrap(rot->yaw + 180.0f);
        active = true;
    }
    turnHead(player, rot, pos, BlockPos{static_cast<int>(std::floor(pos.x)), footY,
                                        static_cast<int>(std::floor(pos.z))});
    if (!lockY || footY < levelY) levelY = footY; // follow you until locked, or after a drop
    if (!gameMode.load()) return; // needs one manual placement first
    float dx = pos.x - lastPos.x, dz = pos.z - lastPos.z;
    lastPos = pos;
    const float length = std::sqrt(dx * dx + dz * dz);
    const float reach = length > 0.01f ? extend.load() / length : 0.0f;
    const BlockPos target{static_cast<int>(std::floor(pos.x + dx * reach)),
                          lockY ? levelY : footY,
                          static_cast<int>(std::floor(pos.z + dz * reach))};

    static int cooldown;
    if (cooldown > 0) { --cooldown; return; }

    const void *air = getBlock(region, BlockPos{0, 32767, 0});
    const int startX = static_cast<int>(std::floor(pos.x));
    const int startZ = static_cast<int>(std::floor(pos.z));
    const int steps = std::max(std::abs(target.x - startX), std::abs(target.z - startZ));
    for (int i = 0; i <= steps; ++i) {
        const float t = steps ? static_cast<float>(i) / steps : 0.0f;
        const BlockPos cell{startX + static_cast<int>(std::lround((target.x - startX) * t)),
                            target.y,
                            startZ + static_cast<int>(std::lround((target.z - startZ) * t))};
        if (getBlock(region, cell) != air) continue;
        bool placed = tryPlace(region, air, stack, cell);
        // Diagonal gap: fill a side block first
        for (int side = 0; side < 4 && !placed; ++side) {
            static constexpr int step[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            placed = tryPlace(region, air, stack,
                              {cell.x + step[side][0], cell.y, cell.z + step[side][1]});
        }
        if (placed) cooldown = placeDelay;
        return;
    }
}

void tickHook(void *player) {
    tickOriginal(player);
    if (player) scaffold(player);
}

// A square with an "S": grey when off, green when on
constexpr const char *kIconOff =
    R"(<svg viewBox="0 0 64 64" xmlns="http://www.w3.org/2000/svg"><path fill="#8B8B8B" d="M2 2H62V62H2Z"/><path fill="none" stroke="#FFFFFF" stroke-width="7" d="M44 18H22V32H42V46H20"/></svg>)";
constexpr const char *kIconOn =
    R"(<svg viewBox="0 0 64 64" xmlns="http://www.w3.org/2000/svg"><path fill="#3C8527" d="M2 2H62V62H2Z"/><path fill="none" stroke="#FFFFFF" stroke-width="7" d="M44 18H22V32H42V46H20"/></svg>)";

void updateButton() {
    pl::modmenu::unregisterButton("scaffold.Button");
    shortcutOn = false;
    if (!moduleOn || !showShortcut) return;
    pl::modmenu::ButtonBuilder("scaffold.Button", "Scaffold")
        .moduleId("scaffold")
        .behavior(pl::modmenu::ButtonBehavior::Toggle)
        .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
        .styleColors(0x00000001, 0x00000001, 0x00000001)
        .svgIcon(kIconOff)
        .activeSvgIcon(kIconOn)
        .onEvent([](std::string_view, pl::modmenu::ButtonEvent event, float value) {
            if (event == pl::modmenu::ButtonEvent::StateChanged) shortcutOn = value > 0.5f;
        })
        .registerButton();
}

// The button is created when the module is switched on in the menu
void onToggle(std::string_view, bool value) {
    moduleOn = value;
    updateButton();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const std::string text(value);
    const bool on = text == "true" || text == "1";
    if (key == "headMode") {
        static constexpr std::string_view names[] = {"Normal", "Down", "Backward", "None"};
        if (!text.empty() && text[0] >= '0' && text[0] <= '3') headMode = text[0] - '0';
        for (int i = 0; i < 4; ++i)
            if (text == names[i]) headMode = i;
    } else if (key == "lockY") lockY = on;
    else if (key == "skipCheck") skipCheck = on;
    else if (key == "delay") placeDelay = std::clamp(static_cast<int>(std::strtof(text.c_str(), nullptr)), 0, 10);
    else if (key == "shortcut") { showShortcut = on; updateButton(); }
    else if (key == "turnSpeed") turnSpeed = std::clamp(std::strtof(text.c_str(), nullptr), 10.0f, 180.0f);
    else if (key == "extend") extend = std::clamp(std::strtof(text.c_str(), nullptr), 0.0f, 2.5f);
}

class Scaffold {
public:
    static Scaffold &instance() { static Scaffold mod; return mod; }

    bool load(pl::mod::ModContext &context) { mId = context.id(); return true; }

    bool enable(pl::mod::ModContext &) {
        mRunning = true;
        mWorker = std::thread([this] {
            const std::string status = install();
            if (mRunning) registerMenu(status);
        });
        return true;
    }

    bool disable(pl::mod::ModContext &) {
        moduleOn = false;
        pl::modmenu::unregisterButton("scaffold.Button");
        mRunning = false;
        if (mWorker.joinable()) mWorker.join();
        mTick.reset();
        mGameUse.reset();
        mSurvivalUse.reset();
        return true;
    }

    bool unload(pl::mod::ModContext &) { return true; }

private:
    static void log(const char *message) {
        pl::log::Logger::getOrCreate("Scaffold").error("{}", message);
    }

    template <class Fn> static bool attach(pl::memory::HookHandle &handle, void *target,
                                           Fn detour, Fn *original) {
        handle = pl::memory::HookHandle(target, reinterpret_cast<void *>(detour),
                                        reinterpret_cast<void **>(original),
                                        pl::memory::HookPriority::Normal);
        return handle.installed();
    }

    void registerMenu(const std::string &status) {
        using pl::modmenu::ConfigType;
        const std::string title = "[Scaffold] 1.7 " + status;
        pl::modmenu::ModuleBuilder builder("scaffold", title.c_str());
        builder.description("Places blocks under your feet. By Goolamboi[me]")
            .modId(mId)
            .defaultEnabled(false)
            .hideInHudEditor(true)
            .onToggle(onToggle)
            .onConfigChanged(onConfig);
        builder.config("headMode", "Head Mode", ConfigType::Radio, "0",
                       "Normal,Down,Backward,None", "", "");
        builder.config("shortcut", "Shortcut Button", ConfigType::Toggle, "true", "", "", "");
        builder.config("delay", "Placement Delay (ticks)", ConfigType::SliderInt, "0", "0", "10", "");
        builder.config("lockY", "Lock Y-Level", ConfigType::Toggle, "false", "", "", "");
        builder.config("skipCheck", "Skip Block Check (test)", ConfigType::Toggle, "false", "", "", "");
        builder.config("turnSpeed", "Rotation Speed", ConfigType::SliderFloat, "90.0", "10.0", "180.0", "");
        builder.config("extend", "Extend Distance", ConfigType::SliderFloat, "0.5", "0.0", "2.5", "");
        if (!builder.registerModule()) log("Menu registration failed");
    }

    std::string install() {
        while (mRunning && !scan::gameLoaded())
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!mRunning) return "";

        std::string missing;
        auto find = [&missing](const char *pattern, const char *name) {
            void *address = scan::find(pattern);
            if (!address) missing += std::string(" ") + name;
            return address;
        };
        void *tick = find(sig::NormalTick, "tick");
        void *gameUse = find(sig::GameModeUseItemOn, "use");
        void *survivalUse = find(sig::SurvivalModeUseItemOn, "survivalUse");
        getCarried = reinterpret_cast<CarriedFn>(find(sig::PlayerGetCarriedItem, "item"));
        getBlock = reinterpret_cast<GetBlockFn>(find(sig::BlockSourceGetBlock, "block"));
        applyTurn = reinterpret_cast<TurnFn>(find(sig::LocalPlayerApplyTurnDelta, "turn"));
        if (!missing.empty()) return "MISSING:" + missing;
        if (!attach(mGameUse, gameUse, &gameUseHook, &gameUseOriginal) ||
            !attach(mSurvivalUse, survivalUse, &survivalUseHook, &survivalUseOriginal) ||
            !attach(mTick, tick, &tickHook, &tickOriginal))
            return "HOOK FAILED";
        return "OK";
    }

    std::string mId;
    std::thread mWorker;
    std::atomic<bool> mRunning{false};
    pl::memory::HookHandle mTick, mGameUse, mSurvivalUse;
};
} // namespace

PL_REGISTER_MOD(Scaffold, Scaffold::instance())
