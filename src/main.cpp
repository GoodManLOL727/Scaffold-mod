// Killaura by Goolamboi[me] - Minecraft 1.26.71 (arm64). Only for servers that allow it.
#include <pl/Logger.hpp>
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Scanner.hpp"
#include "Signatures.hpp"

namespace {
struct Vec3 { float x, y, z; };

// Offsets from BedrockTools 1.5.18; kGameModePlayer is inferred
constexpr std::size_t kLevel = 0x1F0, kStateVector = 0x230, kGameModePlayer = 0x8;

using TickFn = void (*)(void *);
using AttackFn = bool (*)(void *, void *, bool, const void *);
using ActorListFn = std::vector<void *> (*)(const void *);
using IsPlayerFn = bool (*)(void *);

TickFn tickOriginal;
AttackFn attackOriginal;
ActorListFn actorList;
IsPlayerFn isPlayer;

std::atomic<bool> enabled{false};
std::atomic<float> range{3.5f};
std::atomic<int> speed{8}; // hits per second

std::atomic<void *> localPlayer{nullptr}, gameMode{nullptr};

template <class T> T &field(const void *obj, std::size_t offset) {
    return *reinterpret_cast<T *>(reinterpret_cast<std::uintptr_t>(obj) + offset);
}

// Learns the GameMode from your first manual hit
bool attackHook(void *gm, void *target, bool sound, const void *hit) {
    void *player = localPlayer.load();
    if (gm && player && field<void *>(gm, kGameModePlayer) == player) gameMode = gm;
    return attackOriginal(gm, target, sound, hit);
}

void aura(void *player) {
    if (localPlayer.exchange(player) != player) gameMode = nullptr;
    void *gm = gameMode.load();
    if (!enabled || !gm) return;

    static std::chrono::steady_clock::time_point last;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::milliseconds(1000 / speed.load())) return;

    void *level = field<void *>(player, kLevel);
    auto *mine = field<Vec3 *>(player, kStateVector);
    if (!level || !mine) return;

    void *best = nullptr;
    Vec3 bestPos{};
    float bestDistance = range.load() * range.load();
    for (void *actor : actorList(level)) { // players only
        if (!actor || actor == player || !isPlayer(actor)) continue;
        auto *theirs = field<Vec3 *>(actor, kStateVector);
        if (!theirs) continue;
        const float dx = theirs->x - mine->x, dy = theirs->y - mine->y, dz = theirs->z - mine->z;
        const float distance = dx * dx + dy * dy + dz * dz;
        // Skip your own copy in the built-in server
        if (distance > 0.04f && distance <= bestDistance) {
            best = actor;
            bestPos = *theirs;
            bestDistance = distance;
        }
    }
    if (!best) return;
    last = now;
    attackOriginal(gm, best, true, &bestPos);
}

void tickHook(void *player) {
    tickOriginal(player);
    if (player) aura(player);
}

void onToggle(std::string_view, bool value) { enabled = value; }

void onConfig(std::string_view, std::string_view key, std::string_view value) {
    const float number = std::strtof(std::string(value).c_str(), nullptr);
    if (key == "range") range = std::clamp(number, 2.0f, 50.0f);
    else if (key == "speed") speed = std::clamp(static_cast<int>(number), 1, 15);
}

class Killaura {
public:
    static Killaura &instance() { static Killaura mod; return mod; }

    bool load(pl::mod::ModContext &context) { mId = context.id(); return true; }

    bool enable(pl::mod::ModContext &) {
        using pl::modmenu::ConfigType;
        pl::modmenu::ModuleBuilder builder("killaura", "Killaura");
        builder.description("Hits the closest player in range. By Goolamboi[me]")
            .modId(mId)
            .defaultEnabled(false)
            .hideInHudEditor(true)
            .onToggle(onToggle)
            .onConfigChanged(onConfig);
        builder.config("range", "Range", ConfigType::SliderFloat, "3.5", "2.0", "50.0", "");
        builder.config("speed", "Hits Per Second", ConfigType::SliderInt, "8", "1", "15", "");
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
        mAttack.reset();
        return true;
    }

    bool unload(pl::mod::ModContext &) { return true; }

private:
    static void log(const char *message) {
        pl::log::Logger::getOrCreate("Killaura").error("{}", message);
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
        void *attack = scan::find(sig::GameModeAttackInternal);
        actorList = reinterpret_cast<ActorListFn>(scan::find(sig::LevelGetRuntimeActorList));
        isPlayer = reinterpret_cast<IsPlayerFn>(scan::find(sig::ActorIsPlayer));
        if (!tick || !attack || !actorList || !isPlayer) {
            log("Inactive: a signature did not match exactly once");
            return;
        }
        if (!attach(mAttack, attack, &attackHook, &attackOriginal) ||
            !attach(mTick, tick, &tickHook, &tickOriginal))
            log("A hook failed to install");
    }

    std::string mId;
    std::thread mWorker;
    std::atomic<bool> mRunning{false};
    pl::memory::HookHandle mTick, mAttack;
};
} // namespace

PL_REGISTER_MOD(Killaura, Killaura::instance())
 
