// Crash test: a mod menu switch and nothing else (no hooks, no game memory)
#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#include <string>
#include <string_view>

namespace {
void onToggle(std::string_view, bool) {}

class Scaffold {
public:
    static Scaffold &instance() { static Scaffold mod; return mod; }
    bool load(pl::mod::ModContext &context) { mId = context.id(); return true; }
    bool enable(pl::mod::ModContext &) {
        pl::modmenu::ModuleBuilder builder("scaffold", "[Scaffold] MENU TEST");
        builder.description("Does nothing. Crash test only.")
            .modId(mId)
            .defaultEnabled(false)
            .hideInHudEditor(true)
            .onToggle(onToggle);
        return builder.registerModule();
    }
    bool disable(pl::mod::ModContext &) { return true; }
    bool unload(pl::mod::ModContext &) { return true; }

private:
    std::string mId;
};
} // namespace

PL_REGISTER_MOD(Scaffold, Scaffold::instance())
