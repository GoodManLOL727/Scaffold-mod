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

TickFn tickOriginal;
using CameraFn = void (*)(void *, void *, void *);
CameraFn cameraOriginal;
using SetHeadFn = void (*)(void *, float, float);
SetHeadFn setHead;
std::atomic<bool> backward{true};
int lookTicks, cooldown;   // keep looking down briefly; wait between blocks
UseItemOnFn gameUseOriginal, survivalUseOriginal;
CarriedFn getCarried;
GetBlockFn getBlock;

// Settings from the mod menu
std::atomic<bool> enabled{false}, lookDown{true}, lockY{false};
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
Vec3 lastPos;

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
        return true;
    }
    return false;
}

void stop(Vec2 *rot) {
    (void)rot;
    lookTicks = 0;
    active = false;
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
    if (!enabled || !gameMode.load() || !region || !stack ||
        !field<std::uint8_t>(stack, kStackValid) || !field<std::uint8_t>(stack, kStackCount) ||
        !field<void *>(stack, kStackBlock)) {
        stop(rot);
        return;
    }

    const Vec3 pos = field<Vec3>(state, 0);
    const int footY = static_cast<int>(std::floor(pos.y - kEyeHeight - 0.2f));
    if (!active) {
        levelY = footY;
        lastPos = pos;
        active = true;
    }
    if (lookTicks > 0) --lookTicks;

    float dx = pos.x - lastPos.x, dz = pos.z - lastPos.z;
    lastPos = pos;
    const float length = std::sqrt(dx * dx + dz * dz);
    const float reach = length > 0.01f ? extend.load() / length : 0.0f;
    const BlockPos target{static_cast<int>(std::floor(pos.x + dx * reach)),
                          lockY ? levelY : footY,
                          static_cast<int>(std::floor(pos.z + dz * reach))};

    const void *air = getBlock(region, BlockPos{0, 32767, 0});
    if (getBlock(region, target) != air) return;
    lookTicks = 20;
    if (cooldown > 0) { --cooldown; return; }
    cooldown = 3; // at most 5 blocks per second
    if (tryPlace(region, air, stack, target)) return;
    // Diagonal gap: fill a side block first, the target follows on the next tick
    for (const BlockPos side : {BlockPos{target.x - 1, target.y, target.z},
                                BlockPos{target.x + 1, target.y, target.z},
                                BlockPos{target.x, target.y, target.z - 1},
                                BlockPos{target.x, target.y, target.z + 1}}) {
        if (tryPlace(region, air, stack, side)) return;
    }
}

// Every frame, after the camera updates the player: ease the pitch only.
// The camera stays free; Backward also turns the player model around.
void cameraHook(void *self, void *context, void *player) {
    cameraOriginal(self, context, player);
    if (!player || player != localPlayer.load()) return;
    auto *rot = field<Vec2 *>(player, kRotation);
    if (!rot) return;
    static float blend; // 0 = normal, 1 = fully looking down
    static std::chrono::steady_clock::time_point last;
    const auto now = std::chrono::steady_clock::now();
    const float seconds = std::min(std::chrono::duration<float>(now - last).count(), 0.05f);
    last = now;
    const bool down = lookDown && lookTicks > 0;
    const float change = seconds * turnSpeed.load() / 30.0f; // 90 = a third of a second
    blend = std::clamp(blend + (down ? change : -change), 0.0f, 1.0f);
    static bool turned; // true while the head is away from the camera
    const float cameraYaw = rot->yaw;
    if (blend <= 0.0f) {
        if (turned && setHead) setHead(player, cameraYaw, cameraYaw);
        turned = false;
        return;
    }
    const float curve = blend * blend * (3.0f - 2.0f * blend); // ease in and out
    rot->pitch += (kLookDownPitch - rot->pitch) * curve;
    static float turn; // eases between 0 and 180 degrees
    turn += ((backward ? 180.0f : 0.0f) - turn) * std::min(seconds * 8.0f, 1.0f);
    const float yaw = std::remainder(cameraYaw + turn * curve, 360.0f);
    rot->yaw = yaw; // turns the body
    if (setHead) setHead(player, yaw, yaw);
    turned = true;
}

void tickHook(void *player) {
    tickOriginal(player);
    if (player) scaffold(player);
}

void onToggle(std::string_view, bool value) { enabled = value; }

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const std::string text(value);
    const bool on = text == "true" || text == "1";
    if (key == "lookDown") lookDown = on;
    else if (key == "lockY") lockY = on;
    else if (key == "backward") backward = on;
    else if (key == "turnSpeed") turnSpeed = std::clamp(std::strtof(text.c_str(), nullptr), 10.0f, 180.0f);
    else if (key == "extend") extend = std::clamp(std::strtof(text.c_str(), nullptr), 0.0f, 2.5f);
}

class Scaffold {
public:
    static Scaffold &instance() { static Scaffold mod; return mod; }

    bool load(pl::mod::ModContext &context) { mId = context.id(); return true; }

    bool enable(pl::mod::ModContext &) {
        using pl::modmenu::ConfigType;
        pl::modmenu::ModuleBuilder builder("scaffold", "[Scaffold] Lite 2");
        builder.description("Places blocks under your feet. By Goolamboi[me]")
            .modId(mId)
            .defaultEnabled(false)
            .hideInHudEditor(true)
            .onToggle(onToggle)
            .onConfigChanged(onConfig);
        builder.config("lookDown", "Look Down at Block", ConfigType::Toggle, "true", "", "", "");
        builder.config("backward", "Backward (head and body)", ConfigType::Toggle, "true", "", "", "");
        builder.config("lockY", "Lock Y-Level", ConfigType::Toggle, "false", "", "", "");
        builder.config("turnSpeed", "Rotation Speed", ConfigType::SliderFloat, "90.0", "10.0", "180.0", "");
        builder.config("extend", "Extend Distance", ConfigType::SliderFloat, "0.5", "0.0", "2.5", "");
        if (!builder.registerModule()) log("Menu registration failed");
        mRunning = true;
        mWorker = std::thread([this] { install(); });
        return true;
    }

    bool disable(pl::mod::ModContext &) {
        enabled = false;
        mRunning = false;
        if (mWorker.joinable()) mWorker.join();
        mTick.reset();
        mCamera.reset();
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

    void install() {
        while (mRunning && !scan::gameLoaded())
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!mRunning) return;

        void *tick = scan::find(sig::NormalTick);
        void *gameUse = scan::find(sig::GameModeUseItemOn);
        void *survivalUse = scan::find(sig::SurvivalModeUseItemOn);
        getCarried = reinterpret_cast<CarriedFn>(scan::find(sig::PlayerGetCarriedItem));
        getBlock = reinterpret_cast<GetBlockFn>(scan::find(sig::BlockSourceGetBlock));
        if (!tick || !gameUse || !survivalUse || !getCarried || !getBlock) {
            log("Inactive: a signature did not match exactly once");
            return;
        }
        if (!attach(mGameUse, gameUse, &gameUseHook, &gameUseOriginal) ||
            !attach(mSurvivalUse, survivalUse, &survivalUseHook, &survivalUseOriginal) ||
            !attach(mTick, tick, &tickHook, &tickOriginal))
            log("A hook failed to install");
        void *camera = scan::find(sig::UpdatePlayerFromCamera);
        setHead = reinterpret_cast<SetHeadFn>(scan::find(sig::ActorSetHeadRotation));
        if (camera) attach(mCamera, camera, &cameraHook, &cameraOriginal);
    }

    std::string mId;
    std::thread mWorker;
    std::atomic<bool> mRunning{false};
    pl::memory::HookHandle mTick, mGameUse, mSurvivalUse, mCamera;
};
} // namespace

PL_REGISTER_MOD(Scaffold, Scaffold::instance())
