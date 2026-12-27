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

using CameraFn = void (*)(void *, void *, void *);
using SetHeadFn = void (*)(void *, float, float);
CameraFn cameraOriginal;
SetHeadFn setHead;

// Head pose chosen on tick, applied after the camera has updated the player
bool poseActive, poseHasYaw;
float posePitch, poseYaw;

TickFn tickOriginal;
UseItemOnFn gameUseOriginal, survivalUseOriginal;
CarriedFn getCarried;
GetBlockFn getBlock;

// Settings from the mod menu
std::atomic<bool> lockY{false}, skipCheck{false};
std::atomic<bool> moduleOn{false}, showShortcut{true}, paused{false};
std::atomic<int> placeDelay{0};
// 0 Normal (at the block), 1 Down, 2 Backward, 3 None
std::atomic<int> headMode{0};
std::atomic<bool> swingOn{true}, rapidSwitch{false};

using SwingFn = bool (*)(void *, std::uint8_t);
SwingFn swing;
int lookTicks;                 // keeps the head on the block briefly after placing
int *selectedSlot;             // set only while a rapid switch placement is wanted
int switchTo;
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
        const int previous = selectedSlot ? *selectedSlot : 0;
        if (selectedSlot) *selectedSlot = switchTo;
        useItemOn(gameMode.load(), stack, &support, static_cast<std::uint8_t>(s[3]),
                  &hit, interaction, block, true);
        if (selectedSlot) *selectedSlot = previous;
        placing = false;
        aim = Vec3{support.x + 0.5f - 0.5f * s[0], support.y + 0.5f - 0.5f * s[1],
                   support.z + 0.5f - 0.5f * s[2]};
        hasAim = true;
        lookTicks = 15;
        return true;
    }
    return false;
}

float wrap(float degrees) { return std::remainder(degrees, 360.0f); }

// Chooses where the head should point. The camera is never turned.
void turnHead(const Vec2 *rot, const Vec3 &eye, const BlockPos &below) {
    const int mode = headMode;
    poseActive = mode != 3 && lookTicks > 0;
    poseHasYaw = mode == 0 || mode == 2;
    posePitch = kLookDownPitch;
    if (mode == 2) poseYaw = wrap(rot->yaw + 180.0f);
    if (mode != 0) return;
    const Vec3 point = hasAim ? aim : Vec3{below.x + 0.5f, below.y + 0.5f, below.z + 0.5f};
    const float dx = point.x - eye.x, dy = point.y - eye.y, dz = point.z - eye.z;
    const float flat = std::sqrt(dx * dx + dz * dz);
    constexpr float kDegrees = 57.29578f;
    posePitch = std::atan2(-dy, flat) * kDegrees;
    poseYaw = std::atan2(-dx, dz) * kDegrees;
    poseHasYaw = flat > 0.2f;
}

// The game copies the camera angle onto the player here, so change the head afterwards.
// The head glides toward its goal, and glides back to the camera when done.
void cameraHook(void *self, void *context, void *player) {
    cameraOriginal(self, context, player);
    if (!player || player != localPlayer.load()) return;
    auto *rot = field<Vec2 *>(player, kRotation);
    if (!rot) return;

    static bool posing;
    static float pitch, yaw;
    static std::chrono::steady_clock::time_point last;
    const auto now = std::chrono::steady_clock::now();
    const float seconds = std::min(std::chrono::duration<float>(now - last).count(), 0.05f);
    last = now;
    if (!posing) {
        if (!poseActive) return;
        pitch = rot->pitch;
        yaw = rot->yaw;
        posing = true;
    }
    const float goalPitch = poseActive ? posePitch : rot->pitch;
    const float goalYaw = poseActive && poseHasYaw ? poseYaw : rot->yaw;
    const float blend = 1.0f - std::exp(-seconds * turnSpeed.load() / 9.0f);
    pitch += (goalPitch - pitch) * blend;
    yaw = wrap(yaw + wrap(goalYaw - yaw) * blend);
    if (!poseActive && std::fabs(goalPitch - pitch) < 1.0f && std::fabs(wrap(goalYaw - yaw)) < 1.0f) {
        posing = false;
        setHead(player, rot->yaw, rot->yaw);
        return;
    }
    rot->pitch = pitch;
    setHead(player, yaw, yaw);
}

bool isBlock(const void *stack) {
    return stack && field<std::uint8_t>(stack, kStackValid) &&
           field<std::uint8_t>(stack, kStackCount) && field<void *>(stack, kStackBlock);
}

// Returns the first block in the hotbar and remembers its slot. The selected-slot
// offset (0x10) is a guess, so it is used only if it points at the held item.
void *hotbarBlock(void *player, const void *held) {
    void *proxy = field<void *>(player, 0x5A8);
    if (!proxy) return nullptr;
    void *inventory = field<void *>(proxy, 0xB8);
    if (!inventory) return nullptr;
    const auto begin = field<std::uintptr_t>(inventory, 0x140);
    const auto end = field<std::uintptr_t>(inventory, 0x148);
    int *selected = &field<int>(proxy, 0x10);
    if (!begin || end < begin + 9 * 0x98 || *selected < 0 || *selected > 8 ||
        reinterpret_cast<std::uintptr_t>(held) != begin + *selected * 0x98)
        return nullptr;
    for (int slot = 0; slot < 9; ++slot) {
        void *stack = reinterpret_cast<void *>(begin + slot * 0x98);
        if (!isBlock(stack)) continue;
        selectedSlot = selected;
        switchTo = slot;
        return stack;
    }
    return nullptr;
}

void scaffold(void *player) {
    if (localPlayer.exchange(player) != player) { // new world or respawn
        gameMode = nullptr;
        poseActive = false;
        active = false;
    }
    auto *state = field<void *>(player, kStateVector);
    auto *rot = field<Vec2 *>(player, kRotation);
    void *dimension = field<void *>(player, kDimension);
    if (!state || !rot || !dimension) return;
    void *region = field<void *>(dimension, kBlockSource);
    void *stack = getCarried(player);
    const bool enabled = moduleOn && !paused;
    selectedSlot = nullptr;
    if (lookTicks > 0) --lookTicks;
    // Holding something that is not a block: borrow one from the hotbar
    if (enabled && rapidSwitch && stack && !isBlock(stack))
        stack = hotbarBlock(player, stack);
    if (!enabled || !region || !stack ||
        !field<std::uint8_t>(stack, kStackValid) || !field<std::uint8_t>(stack, kStackCount) ||
        (!skipCheck && !field<void *>(stack, kStackBlock))) {
        active = false;
        poseActive = false;
        return;
    }

    const Vec3 pos = field<Vec3>(state, 0);
    const int footY = static_cast<int>(std::floor(pos.y - kEyeHeight - 0.2f));
    if (!active) {
        levelY = footY;
        lastPos = pos;
        hasAim = false;
        active = true;
    }
    turnHead(rot, pos, BlockPos{static_cast<int>(std::floor(pos.x)), footY,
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
        if (placed) {
            cooldown = placeDelay;
            if (swingOn && swing) swing(player, 1); // 1 = building
        }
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
    paused = false;
    if (!moduleOn || !showShortcut) return;
    pl::modmenu::ButtonBuilder("scaffold.Button", "Scaffold")
        .moduleId("scaffold")
        .behavior(pl::modmenu::ButtonBehavior::Toggle)
        .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
        .styleColors(0x00000001, 0x00000001, 0x00000001)
        .svgIcon(kIconOn)
        .activeSvgIcon(kIconOff)
        .onEvent([](std::string_view, pl::modmenu::ButtonEvent event, float value) {
            if (event == pl::modmenu::ButtonEvent::StateChanged) paused = value > 0.5f;
        })
        .registerButton();
}

// The button is created when the module is switched on in the menu
void onToggle(std::string_view, bool value) {
    if (moduleOn.exchange(value) != value) updateButton();
}

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const std::string text(value);
    const bool on = text == "true" || text == "1";
    if (key == "headMode") {
        static constexpr std::string_view names[] = {"Normal", "Down", "Backward", "None"};
        if (!text.empty() && text[0] >= '0' && text[0] <= '3') headMode = text[0] - '0';
        for (int i = 0; i < 4; ++i)
            if (text == names[i]) headMode = i;
    } else if (key == "swing") swingOn = on;
    else if (key == "rapid") rapidSwitch = on;
    else if (key == "lockY") lockY = on;
    else if (key == "skipCheck") skipCheck = on;
    else if (key == "delay") placeDelay = std::clamp(static_cast<int>(std::strtof(text.c_str(), nullptr)), 0, 10);
    else if (key == "shortcut") { if (showShortcut.exchange(on) != on) updateButton(); }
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

    void registerMenu(const std::string &status) {
        using pl::modmenu::ConfigType;
        const std::string title = "[Scaffold] 2.0 " + status;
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
        builder.config("swing", "Swing", ConfigType::Toggle, "true", "", "", "");
        builder.config("rapid", "Rapid Switch", ConfigType::Toggle, "false", "", "", "");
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
        void *camera = find(sig::UpdatePlayerFromCamera, "camera");
        setHead = reinterpret_cast<SetHeadFn>(find(sig::ActorSetHeadRotation, "head"));
        swing = reinterpret_cast<SwingFn>(find(sig::LocalPlayerSwing, "swing"));
        // "camera", "head" and "swing" are optional
        const bool placingMissing = !tick || !gameUse || !survivalUse || !getCarried || !getBlock;
        if (placingMissing) return "MISSING:" + missing;
        if (!attach(mGameUse, gameUse, &gameUseHook, &gameUseOriginal) ||
            !attach(mSurvivalUse, survivalUse, &survivalUseHook, &survivalUseOriginal) ||
            !attach(mTick, tick, &tickHook, &tickOriginal))
            return "HOOK FAILED";
        if (!camera || !setHead || !attach(mCamera, camera, &cameraHook, &cameraOriginal))
            return "OK (no head)";
        return "OK";
    }

    std::string mId;
    std::thread mWorker;
    std::atomic<bool> mRunning{false};
    pl::memory::HookHandle mTick, mGameUse, mSurvivalUse, mCamera;
};
} // namespace

PL_REGISTER_MOD(Scaffold, Scaffold::instance())
